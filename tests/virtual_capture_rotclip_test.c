// Host regression test for virtual_capture_relaxed.inc (rotated & large-coordinate clipping).
// gcc -O1 -g -Wall -Wextra -Werror -Iloader/loader tests/virtual_capture_rotclip_test.c -o vcap-rotclip-test -lm && ./vcap-rotclip-test
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct { float x, y, z; uint32_t colour; float u, v; } Vertex;
typedef struct { void *texture; Vertex vertices[6]; } Quad;

static int virtual_capture_rotclip = 1;
static int virtual_capture_rotclip_ab_off = 0;
static unsigned virtual_capture_rotclipped_quads = 0;

#include "virtual_capture_relaxed.inc"

static Vertex mkv(float x, float y, float u, float v, uint32_t col) {
    Vertex out = { x, y, 0.0f, col, u, v };
    return out;
}

static Quad make_quad(Vertex a, Vertex b, Vertex c, Vertex d) {
    Quad q;
    q.texture = NULL;
    q.vertices[0] = a; q.vertices[1] = b; q.vertices[2] = c;
    q.vertices[3] = c; q.vertices[4] = d; q.vertices[5] = a;
    return q;
}

static Quad reverse_winding(const Quad *in) {
    Quad out = *in;
    for (int t = 0; t < 2; ++t) {
        Vertex tmp = out.vertices[t * 3 + 1];
        out.vertices[t * 3 + 1] = out.vertices[t * 3 + 2];
        out.vertices[t * 3 + 2] = tmp;
    }
    return out;
}

static double clipped_abs_area(const Quad *q, unsigned *out_count) {
    Vertex clipped[30];
    unsigned count = clip_quad(q->vertices, clipped);
    assert(count <= 30 && (count % 3) == 0);
    double total = 0.0;
    for (unsigned i = 0; i < count; i += 3) {
        for (unsigned k = 0; k < 3; ++k) {
            assert(clipped[i + k].x >= 0.0f && clipped[i + k].x <= 70.0f);
            assert(clipped[i + k].y >= 0.0f && clipped[i + k].y <= 70.0f);
        }
        const Vertex *a = &clipped[i], *b = a + 1, *c = a + 2;
        double area = ((double)b->x - a->x) * ((double)c->y - a->y) -
                      ((double)b->y - a->y) * ((double)c->x - a->x);
        total += fabs(area) * 0.5;
    }
    if (out_count) *out_count = count;
    return total;
}

int main(void) {
    // 1. Regression: huge finite coordinates (1e20) with a small corner inside [0, 70]^2.
    //    Both windings must fall back (-1) instead of producing winding-dependent clipped areas.
    {
        Quad q = make_quad(
            mkv(10.0f, 20.0f, 0.0f, 0.0f, 0xffffffffu),
            mkv(1e20f, 20.0f + 1e19f, 1.0f, 0.0f, 0xffffffffu),
            mkv(1e20f - 1e19f, 1e20f, 1.0f, 1.0f, 0xffffffffu),
            mkv(10.0f - 1e19f, 1e20f, 0.0f, 1.0f, 0xffffffffu));
        Quad qr = reverse_winding(&q);
        unsigned before = virtual_capture_rotclipped_quads;
        assert(relaxed_quad(&q) == -1);
        assert(relaxed_quad(&qr) == -1);
        assert(virtual_capture_rotclipped_quads == before);
    }

    // 2. Axis-aligned huge boundary-crossing quad must also fall back (-1).
    {
        Quad q = make_quad(
            mkv(10.0f, 20.0f, 0.0f, 0.0f, 0xffffffffu),
            mkv(1e20f, 20.0f, 1.0f, 0.0f, 0xffffffffu),
            mkv(1e20f, 50.0f, 1.0f, 1.0f, 0xffffffffu),
            mkv(10.0f, 50.0f, 0.0f, 1.0f, 0xffffffffu));
        Quad qr = reverse_winding(&q);
        assert(relaxed_quad(&q) == -1);
        assert(relaxed_quad(&qr) == -1);
    }

    // 3. Ordinary rotated boundary-crossing quads: both windings classify as REPLAY_CLIP
    //    and clip to the same area within 1e-4 sq px.
    {
        const double angles[] = { 0.25, 0.78539816339, 1.2, 2.1, -0.6 };
        for (size_t i = 0; i < sizeof(angles) / sizeof(angles[0]); ++i) {
            float cs = (float)cos(angles[i]), sn = (float)sin(angles[i]);
            float cx = 65.0f, cy = 35.0f, hw = 25.0f, hh = 15.0f;
            Vertex v0 = mkv(cx + cs * (-hw) - sn * (-hh), cy + sn * (-hw) + cs * (-hh), 0.0f, 0.0f, 0xffffffffu);
            Vertex v1 = mkv(cx + cs * ( hw) - sn * (-hh), cy + sn * ( hw) + cs * (-hh), 1.0f, 0.0f, 0xffffffffu);
            Vertex v2 = mkv(cx + cs * ( hw) - sn * ( hh), cy + sn * ( hw) + cs * ( hh), 1.0f, 1.0f, 0xffffffffu);
            Vertex v3 = mkv(cx + cs * (-hw) - sn * ( hh), cy + sn * (-hw) + cs * ( hh), 0.0f, 1.0f, 0xffffffffu);
            Quad q = make_quad(v0, v1, v2, v3);
            Quad qr = reverse_winding(&q);
            unsigned before = virtual_capture_rotclipped_quads;
            assert(relaxed_quad(&q) == REPLAY_CLIP);
            assert(relaxed_quad(&qr) == REPLAY_CLIP);
            assert(virtual_capture_rotclipped_quads == before + 2);
            unsigned c1 = 0, c2 = 0;
            double a1 = clipped_abs_area(&q, &c1);
            double a2 = clipped_abs_area(&qr, &c2);
            assert(c1 > 0 && c2 > 0);
            assert(fabs(a1 - a2) < 1e-4);
        }
    }

    // 4. Rotated quad whose bbox overlaps [0, 70]^2 near corner (0, 0) but polygon misses it -> REPLAY_DROP.
    {
        Quad q = make_quad(
            mkv(-10.0f, 5.0f, 0.0f, 0.0f, 0xffffffffu),
            mkv(5.0f, -10.0f, 1.0f, 0.0f, 0xffffffffu),
            mkv(-5.0f, -20.0f, 1.0f, 1.0f, 0xffffffffu),
            mkv(-20.0f, -5.0f, 0.0f, 1.0f, 0xffffffffu));
        assert(relaxed_quad(&q) == REPLAY_DROP);
    }

    // 5. Switch precedence: exp_vcaprotclip0 (virtual_capture_rotclip = 0) and A/B off both return -1.
    {
        Quad q = make_quad(
            mkv(55.0f, 10.0f, 0.0f, 0.0f, 0xffffffffu),
            mkv(85.0f, 25.0f, 1.0f, 0.0f, 0xffffffffu),
            mkv(75.0f, 55.0f, 1.0f, 1.0f, 0xffffffffu),
            mkv(45.0f, 40.0f, 0.0f, 1.0f, 0xffffffffu));
        unsigned before = virtual_capture_rotclipped_quads;
        virtual_capture_rotclip = 0;
        virtual_capture_rotclip_ab_off = 0;
        assert(relaxed_quad(&q) == -1);
        virtual_capture_rotclip = 1;
        virtual_capture_rotclip_ab_off = 1;
        assert(relaxed_quad(&q) == -1);
        assert(virtual_capture_rotclipped_quads == before);
        virtual_capture_rotclip_ab_off = 0;
        assert(relaxed_quad(&q) == REPLAY_CLIP);
        assert(virtual_capture_rotclipped_quads == before + 1);
    }

    // 6. relaxed_transform accepts finite inputs and rejects NaN/Inf.
    assert(relaxed_transform(1.0f, 2.0f, 1.0f, 1.0f, 45.0f) == 1);
    assert(relaxed_transform(NAN, 2.0f, 1.0f, 1.0f, 0.0f) == 0);
    assert(relaxed_transform(1.0f, 2.0f, INFINITY, 1.0f, 0.0f) == 0);

    printf("virtual_capture_rotclip_test: all assertions passed\n");
    return 0;
}
