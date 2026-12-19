/*
 * (popsicle, 2026-12-01) isp_render_nv12() as a Metal compute kernel: C compiled to LLVM IR and made AIR by
 * work/gpuisp/mk-kernel.sh (no Metal compiler here, and metal2vulkan compiles no source). The same arithmetic as
 * src/camera_isp.c's render_line(), pixel(), lsc_at(), curve() and nv12_pair(), in the same order, so that the GPU's
 * picture is the processor's (work/gpuisp/compare: the PC's lavapipe against camera_isp.c). Plain C only: no library
 * calls, no arrays indexed at run time (a cell's four values picked with selects), every load and store a 32-bit word.
 *
 * gisp(): thread `gid' makes pixels 4 * (gid % gw) .. + 3 of lines 2 * (gid / gw) and the one after it.
 */
#include "gpu_isp.h"

typedef unsigned int u32;
typedef int i32;
#define DEV __attribute__((address_space(1)))
#define INL static inline __attribute__((always_inline))

struct c4 { i32 v0, v1, v2, v3; };
struct rgb { u32 r, g, b; };

INL i32
pick(struct c4 c, u32 i)
{
	return i == 0 ? c.v0 : i == 1 ? c.v1 : i == 2 ? c.v2 : c.v3;
}

INL u32
byte_at(const DEV u32 *w, u32 i)
{
	return (w[i >> 2] >> ((i & 3) * 8)) & 0xff;
}

/* pixel k (0 to 3) of the group of four at byte g: 10 bits above a black of 64 */
INL i32
ten(const DEV u32 *w, u32 g, u32 k)
{
	i32 v = (i32)(byte_at(w, g + k) << 2 | (byte_at(w, g + 4) >> (k * 2) & 3)) - 64;

	return v < 0 ? 0 : v;
}

/* cell() */
INL struct c4
cell(const DEV u32 *w, u32 top, u32 stride, u32 cx)
{
	u32 g0 = top + (cx >> 1) * 5, g1 = g0 + stride, o = (cx & 1) * 2;
	struct c4 c = { ten(w, g0, o), ten(w, g0, o + 1), ten(w, g1, o), ten(w, g1, o + 1) };

	return c;
}

/* curve() */
INL u32
curve(const DEV struct gisp_params *P, float v)
{
	float t = v + 0.5f;
	i32 i = t < 0 ? 0 : t > 4095 ? 4095 : (i32)t;

	return (P->gamma[(u32)i >> 2] >> (((u32)i & 3) * 8)) & 0xff;
}

/* lsc_at() */
INL void
lsc_at(const DEV struct gisp_params *P, float u, float v, float *g0, float *g1, float *g2)
{
	float gx = u * (GISP_LSC_W - 1), gy = v * (GISP_LSC_H - 1);
	i32 x = (i32)gx, y = (i32)gy;

	x = x < 0 ? 0 : x > GISP_LSC_W - 2 ? GISP_LSC_W - 2 : x;
	y = y < 0 ? 0 : y > GISP_LSC_H - 2 ? GISP_LSC_H - 2 : y;
	float fx = gx - x, fy = gy - y;
	float g[3];

#pragma clang loop unroll(full)
	for (int c = 0; c < 3; c++) {
		const DEV float *t = P->lsc + c * GISP_LSC_H * GISP_LSC_W;
		float a = t[y * GISP_LSC_W + x], b = t[y * GISP_LSC_W + x + 1];
		float d = t[(y + 1) * GISP_LSC_W + x], e = t[(y + 1) * GISP_LSC_W + x + 1];

		g[c] = (a * (1 - fx) + b * fx) * (1 - fy) + (d * (1 - fx) + e * fx) * fy;
	}
	*g0 = g[0];
	*g1 = g[1];
	*g2 = g[2];
}

/* pixel(): r, g, b lens-shaded by the gains */
INL struct rgb
pixel(const DEV struct gisp_params *P, float r, float g, float b, float gr, float gg, float gb)
{
	struct rgb out;

	if (P->identity) {
		out.r = curve(P, r * P->m[0]);
		out.g = curve(P, g * P->m[4]);
		out.b = curve(P, b * P->m[8]);
		return out;
	}
	float o0 = P->m[0] * r + P->m[1] * g + P->m[2] * b, o1 = P->m[3] * r + P->m[4] * g + P->m[5] * b,
	      o2 = P->m[6] * r + P->m[7] * g + P->m[8] * b;
	float knee = P->knee;

	if (r > knee * gr || g > knee * gg || b > knee * gb) {
		float v0 = r / gr, v1 = g / gg, v2 = b / gb;
		float w0 = r * P->wb[0], w1 = g * P->wb[1], w2 = b * P->wb[2];

#pragma clang loop unroll(full)
		for (int j = 0; j < 3; j++) {
			float vj = j == 0 ? v0 : j == 1 ? v1 : v2, gj = j == 0 ? gr : j == 1 ? gg : gb;
			float t = (vj - knee) / P->white15, s = P->white * gj * P->wb[j];

			t = t > 1 ? 1 : t;
			if (t > 0) {
				w0 -= w0 > s ? (w0 - s) * t : 0;
				w1 -= w1 > s ? (w1 - s) * t : 0;
				w2 -= w2 > s ? (w2 - s) * t : 0;
			}
		}
		o0 = P->k[0] * w0 + P->k[1] * w1 + P->k[2] * w2;
		o1 = P->k[3] * w0 + P->k[4] * w1 + P->k[5] * w2;
		o2 = P->k[6] * w0 + P->k[7] * w1 + P->k[8] * w2;
	}
	out.r = curve(P, o0);
	out.g = curve(P, o1);
	out.b = curve(P, o2);
	return out;
}

/* render_line()'s pixel x of line row (both the picture's: turned here as render_line() turns them) */
INL struct rgb
render_pixel(const DEV struct gisp_params *P, const DEV u32 *raw, u32 x, u32 row)
{
	u32 width = P->width, height = P->height, x0 = P->x0, y0 = P->y0, cw = P->cw, ch = P->ch;
	u32 cells_w = P->cells_w, cells_h = P->cells_h, stride = P->stride;
	float gr = 1, gg = 1, gb = 1;

	if (P->turned) {
		row = height - 1 - row;
		x = width - 1 - x;
	}
	if (P->magnified) {
		float fy = y0 + (row + 0.5f) * ch / height - 0.5f, ty, v_at;
		u32 cy0 = fy < 0 ? 0 : (u32)fy, cy1;

		cy0 = cy0 > cells_h - 1 ? cells_h - 1 : cy0;
		cy1 = cy0 + 1 > cells_h - 1 ? cells_h - 1 : cy0 + 1;
		ty = fy < (float)cy0 ? 0 : fy - cy0;
		v_at = cells_h > 1 ? (float)cy0 / (cells_h - 1) : 0;
		u32 t0 = P->raw_off + cy0 * 2 * stride, t1 = P->raw_off + cy1 * 2 * stride;
		u32 first = x0 > 0 ? x0 - 1 : 0, end = x0 + cw + 2 < cells_w ? x0 + cw + 2 : cells_w;
		float fx = x0 + (x + 0.5f) * cw / width - 0.5f, tx;
		u32 cx0 = fx < 0 ? 0 : (u32)fx, cx1;

		cx0 = cx0 > cells_w - 1 ? cells_w - 1 : cx0;
		cx0 = cx0 < first ? first : cx0 > end - 1 ? end - 1 : cx0;
		cx1 = cx0 + 1 > end - 1 ? end - 1 : cx0 + 1;
		tx = fx < (float)cx0 ? 0 : fx - cx0;

		/* the two lines' cells mixed, at cx0 and cx1 */
		struct c4 u = cell(raw, t0, stride, cx0), d = cell(raw, t1, stride, cx0);
		i32 ur = pick(u, P->r), dr = pick(d, P->r), ub = pick(u, P->b), db = pick(d, P->b);
		i32 ug0 = pick(u, P->g0), ug1 = pick(u, P->g1), dg0 = pick(d, P->g0), dg1 = pick(d, P->g1);
		float a0 = ur + (dr - ur) * ty, a1 = 0.5f * (ug0 + ug1 + (dg0 + dg1 - ug0 - ug1) * ty), a2 = ub + (db - ub) * ty;

		u = cell(raw, t0, stride, cx1);
		d = cell(raw, t1, stride, cx1);
		ur = pick(u, P->r), dr = pick(d, P->r), ub = pick(u, P->b), db = pick(d, P->b);
		ug0 = pick(u, P->g0), ug1 = pick(u, P->g1), dg0 = pick(d, P->g0), dg1 = pick(d, P->g1);
		float b0 = ur + (dr - ur) * ty, b1 = 0.5f * (ug0 + ug1 + (dg0 + dg1 - ug0 - ug1) * ty), b2 = ub + (db - ub) * ty;

		float c0 = a0 + (b0 - a0) * tx, c1 = a1 + (b1 - a1) * tx, c2 = a2 + (b2 - a2) * tx;

		if (P->lsc_on) {
			lsc_at(P, cells_w > 1 ? (float)cx0 / (cells_w - 1) : 0, v_at, &gr, &gg, &gb);
		}
		return pixel(P, c0 * gr, c1 * gg, c2 * gb, gr, gg, gb);
	}
	u32 cy = y0 + row * ch / height;
	u32 top = P->raw_off + cy * 2 * stride;
	u32 step = (cw << 16) / width, cx = ((x0 << 16) + x * step) >> 16;
	float v_pos = cells_h > 1 ? (float)cy / (cells_h - 1) : 0;
	struct c4 v = cell(raw, top, stride, cx);
	i32 g = pick(v, P->g0) + pick(v, P->g1);

	if (P->lsc_on) {
		lsc_at(P, cells_w > 1 ? (float)cx / (cells_w - 1) : 0, v_pos, &gr, &gg, &gb);
	}
	return pixel(P, pick(v, P->r) * gr, g * 0.5f * gg, pick(v, P->b) * gb, gr, gg, gb);
}

/* nv12_pair()'s luma */
INL u32
luma(const DEV struct gisp_params *P, struct rgb p)
{
	i32 k0 = P->video_range ? 16829 : 19595, k1 = P->video_range ? 33039 : 38470, k2 = P->video_range ? 6416 : 7471;
	i32 oy = (P->video_range ? 16 << 16 : 0) + (1 << 15);

	return (u32)((k0 * (i32)p.r + k1 * (i32)p.g + k2 * (i32)p.b + oy) >> 16) & 0xff;
}

/* nv12_pair()'s Cb and Cr of four pixels (as cb | cr << 8) */
INL u32
chroma(const DEV struct gisp_params *P, struct rgb a, struct rgb b, struct rgb c, struct rgb d)
{
	i32 k3 = P->video_range ? -9714 : -11058, k4 = P->video_range ? -19070 : -21710, k5 = P->video_range ? 28784 : 32768;
	i32 k6 = P->video_range ? 28784 : 32768, k7 = P->video_range ? -24103 : -27439, k8 = P->video_range ? -4681 : -5329;
	i32 R = (i32)(a.r + b.r + c.r + d.r), G = (i32)(a.g + b.g + c.g + d.g), B = (i32)(a.b + b.b + c.b + d.b);
	i32 cb = (k3 * R + k4 * G + k5 * B + (128 << 18) + (1 << 17) - 1) >> 18;
	i32 cr = (k6 * R + k7 * G + k8 * B + (128 << 18) + (1 << 17) - 1) >> 18;

	cb = cb < 0 ? 0 : cb > 255 ? 255 : cb;
	cr = cr < 0 ? 0 : cr > 255 ? 255 : cr;
	return (u32)cb | (u32)cr << 8;
}

void
gisp(const DEV struct gisp_params *P, const DEV u32 *raw, DEV u32 *out, u32 gid)
{
	if (gid >= P->n) {
		return;
	}
	u32 gx = gid % P->gw, gy = gid / P->gw, X = gx * 4, row = gy * 2, last = P->width - 1;
	u32 row2 = row + 1 < P->height ? row + 1 : row;
	struct rgb t0, t1, t2, t3, b0, b1, b2, b3;

	/* (the pixels past the picture's right edge: its last pixel's, a staging buffer's padding no one copies) */
	t0 = render_pixel(P, raw, X > last ? last : X, row);
	t1 = render_pixel(P, raw, X + 1 > last ? last : X + 1, row);
	t2 = render_pixel(P, raw, X + 2 > last ? last : X + 2, row);
	t3 = render_pixel(P, raw, X + 3 > last ? last : X + 3, row);
	b0 = render_pixel(P, raw, X > last ? last : X, row2);
	b1 = render_pixel(P, raw, X + 1 > last ? last : X + 1, row2);
	b2 = render_pixel(P, raw, X + 2 > last ? last : X + 2, row2);
	b3 = render_pixel(P, raw, X + 3 > last ? last : X + 3, row2);

	u32 ys = P->y_stride >> 2;

	out[row * ys + gx] = luma(P, t0) | luma(P, t1) << 8 | luma(P, t2) << 16 | luma(P, t3) << 24;
	if (row + 1 < P->height) {
		out[(row + 1) * ys + gx] = luma(P, b0) | luma(P, b1) << 8 | luma(P, b2) << 16 | luma(P, b3) << 24;
	}
	out[(P->uv_off >> 2) + gy * ys + gx] = chroma(P, t0, t1, b0, b1) | chroma(P, t2, t3, b2, b3) << 16;
}
