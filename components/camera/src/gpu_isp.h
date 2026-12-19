/*
 * (popsicle, 2026-12-01) The moving picture made on the GPU: what isp_render_nv12() does (src/camera_isp.c) as a Metal
 * compute kernel (src/gpu_isp_kernel.c, built to AIR by work/gpuisp/mk-kernel.sh), run through the device the capture
 * daemon is given (metal2vulkan over Turnip). The processor made it in pieces on every core at the user-interactive
 * QoS, the UI's own -- ~30 ms a frame, 25 a second, and the whole phone stuttered while the camera was open.
 *
 * This header is both sides': the kernel's arguments, in the layout the host fills (isp_gpu_params()). Every member
 * 4 bytes, no padding. One thread makes 4 x 2 pixels of the picture: a 32-bit word of each of its two lines of Y
 * and one of CbCr, in a staging buffer of `y_stride' bytes a line (a multiple of 4: the picture's width rounded up),
 * its CbCr lines from `uv_off' on, `y_stride' bytes each too. The host copies the lines into the pixel buffer.
 */
#ifndef GPU_ISP_H
#define GPU_ISP_H

#define GISP_LSC_W      17
#define GISP_LSC_H      13
#define GISP_THREADS    64              /* a threadgroup's */

struct gisp_params {
	unsigned int    width, height;          /* the picture's */
	unsigned int    gw, n;                  /* threads a line ((width + 3) / 4), threads in all (gw * ((height + 1) / 2)) */
	unsigned int    x0, y0, cw, ch;         /* the sensor's part it shows, in 2x2 cells (crop()) */
	unsigned int    cells_w, cells_h;
	unsigned int    stride;                 /* the frame's bytes a line */
	unsigned int    raw_off;                /* where in the raw buffer its first line begins */
	unsigned int    r, b, g0, g1;           /* where red, blue and the two greens are in a cell */
	unsigned int    magnified, turned, video_range, lsc_on, identity;
	unsigned int    y_stride, uv_off;       /* the staging buffer's (above) */
	float           m[9], k[9], wb[3];      /* struct pipe's */
	float           knee, white15, white;   /* WHITE * 0.85f, WHITE * 0.15f, WHITE */
	float           lsc[3 * GISP_LSC_H * GISP_LSC_W];
	unsigned int    gamma[1024];            /* the 4096 bytes of the gamma table */
};

#endif
