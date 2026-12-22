// tinysky: a wallpaper of the real sky, drawn on the CPU, one frame per tick.
//
//   tinysky LAT LON               run as a Wayland background layer
//   tinysky LAT LON W H EPOCH     write the buffer for a W*H monitor to
//                                 stdout as PPM

#define _GNU_SOURCE
#include <math.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#include "layer-shell.h"
#include "stars.h"
#include "viewporter.h"

// Seconds between frames. The sky turns 0.04 degrees in this time, which is
// less than one buffer pixel, so the stars do not jump.
#define TICK_S 10
#define CELL_W 8       // pixels per cell of the coarse colour grid; far clouds are
#define CELL_H 4       // wide and flat, so the cells are too
#define DITHER 64      // side of the dither tile
// Screen pixels per buffer pixel. The compositor scales the buffer up. At 1 a
// 4K frame stalls niri for 4 ms, at 2 for 1.5 ms, and only detail finer than
// 2 pixels is lost.
#define DOWN 2
#define FOV 190.0      // degrees of horizon across the whole desktop
#define BANDS 60       // bands of declination that hold the faint stars
#define DUST 32        // most faint stars in one cell of a band
#define SPILL 32       // bytes that render may write past the last pixel
#define DEG 57.29578f

static double lat, lon;

// ------------------------------------------------------------------ maths --

// Eight grid nodes at a time. The compiler lowers these to what the CPU has.
typedef float vf __attribute__((vector_size(32)));
typedef int32_t vi __attribute__((vector_size(32)));
typedef uint32_t vu __attribute__((vector_size(32)));
typedef int64_t vl __attribute__((vector_size(32)));
typedef uint16_t vs __attribute__((vector_size(32)));
#define LANES 8

// The four bytes of a pixel: blue, green, red, and how much starlight gets
// through. The compositor ignores the last one.
typedef uint8_t bytes __attribute__((vector_size(4)));
typedef uint8_t bytes8 __attribute__((vector_size(32), aligned(4))); // eight pixels
typedef float colour __attribute__((vector_size(16)));

static inline int any(vi m)
{
	vl q = (vl)m;
	return (q[0] | q[1] | q[2] | q[3]) != 0;
}

static inline vf vmax(vf a, vf b)
{
	vi m = a > b;
	return (vf)(((vi)a & m) | ((vi)b & ~m));
}

static inline vf vclamp(vf x)
{
	return -vmax(-vmax(x, (vf){ 0 }), (vf){ 0 } - 1);
}

static inline vf vsmooth(float a, float b, vf x)
{
	x = vclamp((x - a) * (1 / (b - a)));
	return x * x * (3 - 2 * x);
}

// gcc and clang turn these two loops into one instruction each.
static inline vf vsqrt(vf x)
{
	for (int i = 0; i < LANES; i++)
		x[i] = sqrtf(x[i]);
	return x;
}

static inline vf vfloor(vf x)
{
	for (int i = 0; i < LANES; i++)
		x[i] = floorf(x[i]);
	return x;
}

// fminf and fmaxf are library calls.
static float minf(float a, float b)
{
	return a < b ? a : b;
}

static float maxf(float a, float b)
{
	return a > b ? a : b;
}

static float clampf(float x, float a, float b)
{
	return minf(maxf(x, a), b);
}

static float smooth(float a, float b, float x)
{
	x = clampf((x - a) / (b - a), 0, 1);
	return x * x * (3 - 2 * x);
}

static float dot(const float a[3], const float b[3])
{
	return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

// How much of a pattern the grid can hold. size is the step between two nodes,
// in units of the pattern. A coarser step shows the cells, not the pattern.
static float keep(float size)
{
	return smooth(0.6f, 0.22f, size);
}

static uint32_t hash(uint32_t h)
{
	h ^= h >> 15;
	h *= 0x2c1b3c6du;
	h ^= h >> 12;
	h *= 0x297a2d39u;
	return h ^ h >> 15;
}

// A sine made of two parabolas. A full turn is 2^32, so angles wrap for free.
static inline vf wave(vu turn)
{
	vf a = __builtin_convertvector((vi)turn, vf) * 0x1p-32f;
	return a * (8 - 16 * (vf)((vi)a & 0x7fffffff));
}

static inline vf corner(vu h, uint32_t turn, vf x, vf y)
{
	h = (h ^ h >> 15) * 0x2c1b3c6du + turn; // only the high bits need to be random
	return wave(h) * x + wave(h + (1u << 30)) * y;
}

// Gradient noise in about [-0.7, 0.7]. The gradients rotate with turn, so the
// pattern changes shape in place. It repeats every 256 units of x.
static inline vf noise(vf x, vf y, uint32_t turn)
{
	const uint32_t kx = 0x8d000000u, ky = 0xd8163841u;
	vf xf = vfloor(x), yf = vfloor(y);
	vu h = (vu)__builtin_convertvector(xf, vi) * kx + (vu)__builtin_convertvector(yf, vi) * ky;
	x -= xf;
	y -= yf;
	vf u = x * x * x * (x * (x * 6 - 15) + 10), v = y * y * y * (y * (y * 6 - 15) + 10);
	vf a = corner(h, turn, x, y), b = corner(h + kx, turn, x - 1, y);
	vf c = corner(h + ky, turn, x, y - 1), d = corner(h + kx + ky, turn, x - 1, y - 1);
	a += (b - a) * u;
	c += (d - c) * u;
	return a + (c - a) * v;
}

// -------------------------------------------------------------------- sky --

struct sky {
	// Turns an equatorial unit vector into right, forward, up for a viewer
	// who faces the equator.
	float rot[3][3];
	float elongation;      // angle between sun and moon, radians
	float sun_az, sun_alt, moon_az, moon_alt; // degrees; azimuth is from the view direction
	float zenith[3], horizon[3], glow[3], cloud[3]; // linear light: blue, green, red
	float night;           // 0 in daylight, 1 when the stars are out
	float moonlight;
};

static void rotate(const float m[3][3], const float v[3], float out[3])
{
	for (int i = 0; i < 3; i++)
		out[i] = dot(m[i], v);
}

static void ecliptic(double l, double b, double eps, float e[3])
{
	e[0] = cos(b) * cos(l);
	e[1] = cos(eps) * cos(b) * sin(l) - sin(eps) * sin(b);
	e[2] = sin(eps) * cos(b) * sin(l) + cos(eps) * sin(b);
}

// Low-precision ephemeris: the sun is good to 0.01 degrees, the moon to 0.3.
static void look(double t, struct sky *s)
{
	const double rad = M_PI / 180;
	double d = t / 86400.0 - 10957.5, c = d / 36525; // days and centuries since J2000
	double g = (357.529 + 0.98560028 * d) * rad;
	double sl = (280.459 + 0.98564736 * d + 1.915 * sin(g) + 0.020 * sin(2 * g)) * rad;
	double ml = (218.32 + 481267.881 * c + 6.29 * sin((135.0 + 477198.87 * c) * rad) -
	             1.27 * sin((259.3 - 413335.36 * c) * rad) + 0.66 * sin((235.7 + 890534.22 * c) * rad) +
	             0.21 * sin((269.9 + 954397.74 * c) * rad) - 0.19 * sin((357.5 + 35999.05 * c) * rad) -
	             0.11 * sin((186.5 + 966404.03 * c) * rad)) * rad;
	double mb = (5.13 * sin((93.3 + 483202.02 * c) * rad) + 0.28 * sin((228.2 + 960400.89 * c) * rad) -
	             0.28 * sin((318.3 + 6003.15 * c) * rad) - 0.17 * sin((217.6 - 407332.21 * c) * rad)) * rad;
	double eps = (23.439 - 0.00000036 * d) * rad;
	double lst = (18.697374558 + 24.06570982441908 * d) * 15 * rad + lon * rad;

	double cl = cos(lst), sn = sin(lst), cp = cos(lat * rad), sp = sin(lat * rad);
	double f = lat < 0 ? -1 : 1;
	float rot[3][3] = { { f * sn, -f * cl, 0 }, { f * cl * sp, f * sn * sp, -f * cp }, { cl * cp, sn * cp, sp } };
	memcpy(s->rot, rot, sizeof rot);

	float se[3], me[3], sun[3], moon[3];
	ecliptic(sl, 0, eps, se);
	ecliptic(ml, mb, eps, me);
	s->elongation = acosf(clampf(dot(se, me), -1, 1));
	rotate(s->rot, se, sun);
	rotate(s->rot, me, moon);
	// The moon is 60.3 Earth radii away, so the viewer sees it lower than
	// the centre of the Earth does.
	moon[2] -= 1 / 60.3f;
	float len = sqrtf(dot(moon, moon));
	for (int i = 0; i < 3; i++)
		moon[i] /= len;
	s->sun_az = atan2f(sun[0], sun[1]) * DEG;
	s->sun_alt = asinf(sun[2]) * DEG;
	s->moon_az = atan2f(moon[0], moon[1]) * DEG;
	s->moon_alt = asinf(moon[2]) * DEG;
}

// Colours by sun altitude. glow is light added toward the sun.
static const struct {
	float alt;
	uint32_t zenith, horizon, glow, cloud;
} keys[] = {
	{ -18, 0x050918, 0x16213f, 0x000000, 0x1a2136 }, // night
	{ -10, 0x081032, 0x1f2f68, 0x201a34, 0x262e52 }, // blue hour
	{ -5, 0x0e1840, 0x443f74, 0xa8503c, 0x6a4a66 },
	{ -1, 0x1a2c60, 0x86647e, 0xf87830, 0xf08468 },  // sunrise and sunset
	{ 3, 0x264a86, 0xb8a8a4, 0xf8a848, 0xffc890 },   // golden hour
	{ 10, 0x2456a0, 0xa6c4dc, 0x9c9c98, 0xfff0dc },
	{ 40, 0x1e54a6, 0xa2c8e6, 0x6c7c8c, 0xffffff },  // midday
};
#define NKEYS (int)(sizeof keys / sizeof *keys)

// Squares and square roots stand in for the sRGB curve.
static void mix_hex(uint32_t a, uint32_t b, float f, float out[3])
{
	for (int c = 0; c < 3; c++) {
		float x = (a >> 8 * c & 255) / 255.0f, y = (b >> 8 * c & 255) / 255.0f;
		out[c] = x * x + (y * y - x * x) * f;
	}
}

static void light_at(double t, struct sky *s)
{
	look(t, s);
	int i = 0;
	while (i < NKEYS - 2 && s->sun_alt > keys[i + 1].alt)
		i++;
	float f = clampf((s->sun_alt - keys[i].alt) / (keys[i + 1].alt - keys[i].alt), 0, 1);
	mix_hex(keys[i].zenith, keys[i + 1].zenith, f, s->zenith);
	mix_hex(keys[i].horizon, keys[i + 1].horizon, f, s->horizon);
	mix_hex(keys[i].glow, keys[i + 1].glow, f, s->glow);
	mix_hex(keys[i].cloud, keys[i + 1].cloud, f, s->cloud);
	s->night = smooth(-4, -14, s->sun_alt);
	s->moonlight = (1 - cosf(s->elongation)) / 2 * smooth(-2, 15, s->moon_alt) * s->night;
}

// Brightness of the Milky Way toward an equatorial unit vector. The noise runs
// on a stereographic map of the sphere, which has no seam and keeps its grain
// round.
static vf galaxy(vf x, vf y, vf z)
{
	vf b = -0.8676661f * x - 0.1980764f * y + 0.4559838f * z; // toward the north pole of the galaxy
	vf c = -0.0548755f * x - 0.8734371f * y - 0.4838350f * z; // toward its centre
	vf d = 0.4941096f * x - 0.4448296f * y + 0.7469822f * z;
	vf core = vmax(c, (vf){ 0 });
	core *= core;
	vf wide = b / (0.13f + 0.1f * core), band = 1 / (1 + wide * wide);
	band *= band;
	if (!any(band > 0.01f))
		return (vf){ 0 };
	vf k = 4 / (1.05f + b), u = c * k, v = d * k;
	vf n = noise(u, v, 0) + 0.6f * noise(u * 2, v * 2, 0) + 0.4f * noise(u * 5, v * 5, 0);
	vf lane = (b - 0.02f + 0.07f * n) / 0.045f; // dust in front of the stars
	return band * (0.35f + 0.65f * core) * vmax(1 + 0.9f * n, (vf){ 0 }) * (1 - (0.35f + 0.5f * core) / (1 + lane * lane));
}

// The coarse grid, one row at a time.
struct grid {
	int n;                 // vectors in a row
	vf *sine, *cosine;     // of the azimuth
	vf *sun2, *moon2;      // squared azimuth from the sun and the moon, in degrees
	vf *across, *along;    // direction of the sun, seen from a cloud
	vf *veil, *old;        // cloud density in this row and the row above
	float far;             // distance to the clouds in the row above
	float drift, gap;
	uint32_t turn;
};

// Draws one row of grid nodes. A node has 4 levels with 3 fraction bits: blue,
// green, red, and how much starlight gets through. size is the height of the
// frame and pitch is the width of a cell, both in degrees.
static void sky_row(const struct sky *s, struct grid *g, float alt, float size, float pitch, vl *node)
{
	static const float moon_col[3] = { 0.0026f, 0.0016f, 0.0012f }, milk_col[3] = { 0.070f, 0.052f, 0.047f };
	float up = sinf(alt / DEG), flat = cosf(alt / DEG), depth = maxf(up, 0) + 0.12f;
	float ds = (alt - s->sun_alt) * (alt - s->sun_alt), dm = (alt - s->moon_alt) * (alt - s->moon_alt);
	float sun_size = 1 / (size * size * 0.0014f), moon_size = 1 / (size * size * 0.0013f);
	float high = smooth(0, 14, s->sun_alt), sun_col[3] = { 0.05f + 0.43f * high, 0.21f + 0.36f * high, 0.6f };
	float red = 0.65f * (1 - high); // how much blue the low sun takes out of the sky around it
	float full = 0.025f * (1 - cosf(s->elongation)) * (0.2f + 0.8f * s->night);
	float thin = expf(-maxf(alt, 0) / 13), milky = smooth(0.6f, 1, s->night) * smooth(0, 16, alt) * (1 - 0.7f * s->moonlight);

	// The clouds lie on a flat deck. pace is the longest step between nodes on
	// the deck. across and along turn differences between nodes into the slope.
	float far = 2.3f * flat / depth, pace = pitch / DEG * maxf(far, 1.15f / (depth * depth));
	float f2 = 0.5f * keep(2 * pace), f4 = 0.22f * keep(4 * pace), f9 = 0.09f * keep(9 * pace);
	float across = 0.09f * DEG / (copysignf(maxf(fabsf(far), 0.02f), far) * pitch), along = 0.09f / (far - g->far + 1e-6f);
	float most = keep(pace) * smooth(-3, 20, alt) * (0.85f - 0.55f * s->night);
	vf *veil = g->old;
	g->old = g->veil;
	g->veil = veil;
	g->far = far;

	vf before = { 0 };
	for (int i = 0; i < g->n; i++) {
		vf x = far * g->sine[i] + g->drift, y = far * g->cosine[i];
		vf gap = g->gap + 0.35f * noise(x / 3, y / 3, g->turn), cover = { 0 }, day = { 0 };
		veil[i] = noise(x * 0.8f, y, g->turn) + f2 * noise(x * 1.6f + y * 1.2f, y * 1.6f - x * 1.2f, g->turn * 2) - gap;
		// The other octaves only matter where they can open a cloud. They
		// feather it, but the light follows the smooth shape without them.
		if (any(veil[i] > -0.35f)) {
			vf left = __builtin_shufflevector(before, veil[i], 7, 8, 9, 10, 11, 12, 13, 14);
			vf slope = (veil[i] - left) * across * g->across[i] + (veil[i] - g->old[i]) * along * g->along[i];
			x += veil[i] * 0.15f;
			vf thick = veil[i] + f4 * noise(x * 4, y * 4, g->turn * 3) + f9 * noise(x * 7 - y * 5, y * 7 + x * 5, g->turn * 5);
			cover = vsmooth(-0.2f, 0.6f, thick) * most;
			day = vclamp(0.95f - 2.2f * slope - 0.45f * vsmooth(0.1f, 1, thick));
		}
		before = veil[i];
		vf lobe = 1 / (1 + g->sun2[i] / 900 + ds / 100), halo = 1 / (1 + (g->sun2[i] + ds) * sun_size);
		vf moon = 1 / (1 + (g->moon2[i] + dm) * moon_size), milk = { 0 };
		lobe *= vsqrt(lobe);
		halo *= halo;
		moon *= moon * full;
		if (milky > 0) {
			const float (*r)[3] = s->rot;
			vf a = flat * g->sine[i], b = flat * g->cosine[i];
			milk = milky * galaxy(r[0][0] * a + r[1][0] * b + r[2][0] * up, r[0][1] * a + r[1][1] * b + r[2][1] * up,
			                      r[0][2] * a + r[1][2] * b + r[2][2] * up);
		}
		vu level[4];
		for (int c = 0; c < 3; c++) {
			vf glow = s->glow[c] * lobe;
			vf sky = (s->zenith[c] + (s->horizon[c] - s->zenith[c]) * thin) * (1 - red * lobe) + glow + milk_col[c] * milk + sun_col[c] * halo + moon;
			vf lit = s->cloud[c] + glow * 0.5f, dark = (s->zenith[c] + s->horizon[c]) * 0.3f + lit * 0.25f;
			sky += (dark + (lit - dark) * day - sky) * cover + moon_col[c] * s->moonlight * (1 + 2 * cover);
			level[c] = (vu)__builtin_convertvector(16 + 2008 * vsqrt(vclamp(sky)), vi); // headroom for the dither
		}
		level[3] = (vu)__builtin_convertvector(16 + 2008 * (1 - cover) * (1 - cover), vi);
		vu lo = level[0] | level[1] << 16, hi = level[2] | level[3] << 16;
		node[2 * i] = (vl)__builtin_shufflevector(lo, hi, 0, 8, 1, 9, 2, 10, 3, 11);
		node[2 * i + 1] = (vl)__builtin_shufflevector(lo, hi, 4, 12, 5, 13, 6, 14, 7, 15);
	}
}

// ---------------------------------------------------------------- drawing --

struct canvas {
	bytes *px;
	int w, h;
	float left; // column of the left edge, counted from the desktop centre
	float dpp;  // degrees per pixel
	const struct sky *sky;
};

static void add(bytes *p, colour light)
{
	light += __builtin_convertvector(*p, colour);
	for (int i = 0; i < 4; i++)
		light[i] = minf(light[i], 255);
	*p = __builtin_convertvector(light, bytes);
}

// Finds the pixel of a unit vector. margin is in degrees. Returns 0 when the
// vector is out of the frame, and -1 when it is behind the viewer: a frame that
// is taller than 90 degrees goes on past the zenith.
static int place(const struct canvas *c, const float v[3], float margin, float *x, float *y)
{
	float az = atan2f(v[0], v[1]) * DEG, alt = asinf(clampf(v[2], -1, 1)) * DEG;
	float my = margin / c->dpp, mx = my / sqrtf(maxf(1 - v[2] * v[2], 1e-4f));
	for (int side = 1; side >= -1; side -= 2) {
		*x = az / c->dpp - c->left;
		*y = c->h - alt / c->dpp;
		if (*x >= -mx && *x < c->w + mx && *y >= -my && *y < c->h + my)
			return side;
		az -= copysignf(180, az);
		alt = 180 - alt;
	}
	return 0;
}

// Draws one star. shine is its level in a dark sky. Bright stars come out first
// in twilight. warm is its colour, from 0 for blue to 1 for red.
static void star(const struct canvas *c, float x, float y, float shine, float warm)
{
	float night = c->sky->night, level = shine * night - (1 - night) * 60;
	if (!(level >= 1 && x >= 0 && x < c->w - 1 && y >= 0 && y < c->h - 1))
		return;
	int xi = x, yi = y;
	bytes *p = c->px + (size_t)yi * c->w + xi;
	level *= (*p)[3] / 253.0f * smooth(-0.5f, 10, (c->h - y) * c->dpp); // cloud and haze
	if (level < 1)
		return;
	float cold = smooth(0.35f, 0, warm), red = smooth(0.35f, 1, warm);
	colour tint = { 1 - 0.4f * red, 1 - 0.2f * cold - 0.18f * red, 1 - 0.3f * cold };
	if (shine < 230) {
		float fx = x - xi, fy = y - yi;
		tint *= level;
		add(p, tint * (1 - fx) * (1 - fy));
		add(p + 1, tint * fx * (1 - fy));
		add(p + c->w, tint * (1 - fx) * fy);
		add(p + c->w + 1, tint * fx * fy);
		return;
	}
	tint *= minf(level, 255);
	float sigma = 0.6f + shine / 1100;
	int r = (int)(sigma * 3) + 1;
	for (int j = yi - r; j <= yi + r; j++)
		for (int i = xi - r; i <= xi + r; i++)
			if (i >= 0 && i < c->w && j >= 0 && j < c->h) {
				float d2 = (i - x) * (i - x) + (j - y) * (j - y);
				add(c->px + (size_t)j * c->w + i, tint * expf(-d2 / (2 * sigma * sigma)));
			}
}

static void stars_over(const struct canvas *c)
{
	float v[3], x, y;
	for (size_t i = 0; i < sizeof stars / sizeof *stars; i++) {
		float ra = stars[i].ra * (float)(2 * M_PI / 65536), dec = stars[i].dec * (float)(M_PI / 2 / 32767);
		float e[3] = { cosf(dec) * cosf(ra), cosf(dec) * sinf(ra), sinf(dec) };
		rotate(c->sky->rot, e, v);
		if (v[2] > 0 && place(c, v, 0, &x, &y))
			star(c, x, y, 900 * powf(10, -0.01f * stars[i].mag), (stars[i].bv / 50.0f + 0.3f) / 1.9f);
	}

	// Faint stars are not in the table. They come from a hash, crowd toward
	// the bright parts of the Milky Way, and turn with the real stars. The
	// sphere is cut into cells of about 3 by 3 degrees, so that only the
	// cells in view cost time. A cell is flat on the screen.
	if (c->sky->night < 0.42f)
		return;
	const float side = (float)M_PI / BANDS;
	for (int band = 0; band < BANDS; band++) {
		float dec = side * (band + 0.5f) - (float)M_PI / 2, cd = cosf(dec), sd = sinf(dec);
		int cells = (int)(2 * BANDS * cd) + 1;
		for (int cell = 0; cell < cells; cell++) {
			float ra = (float)(2 * M_PI) / cells * cell, cr = cosf(ra), sr = sinf(ra);
			float e[3] = { cd * cr, cd * sr, sd }, east[3] = { -sr, cr, 0 }, north[3] = { -sd * cr, -sd * sr, cd };
			rotate(c->sky->rot, e, v);
			int face = v[2] < -0.04f ? 0 : place(c, v, 2.5f, &x, &y);
			if (!face)
				continue;
			float ve[3], vn[3], flat = maxf(1 - v[2] * v[2], 1e-4f), k = side * DEG / c->dpp;
			rotate(c->sky->rot, east, ve);
			rotate(c->sky->rot, north, vn);
			float xe = (v[1] * ve[0] - v[0] * ve[1]) / flat * k, ye = -face * ve[2] / sqrtf(flat) * k;
			float xn = (v[1] * vn[0] - v[0] * vn[1]) / flat * k, yn = -face * vn[2] / sqrtf(flat) * k;
			int n = DUST * minf(0.18f + 1.6f * galaxy((vf){ 0 } + e[0], (vf){ 0 } + e[1], (vf){ 0 } + e[2])[0], 1);
			for (int i = 0; i < n; i++) {
				uint32_t r = hash((band * 128 + cell) * 64 + i + 1);
				float a = (r & 1023) / 1024.0f - 0.5f, b = (r >> 10 & 1023) / 1024.0f - 0.5f;
				// Each magnitude has about 3 times more stars than the last.
				float shine = minf(17 / sqrtf((r >> 20) / 4096.0f + 1e-3f), 90);
				star(c, x + a * xe + b * xn, y + a * ye + b * yn, shine, (r >> 8 & 255) / 340.0f);
			}
		}
	}
}

// Draws the disc of the sun or the moon behind the clouds. (ax, ay) points
// from the moon to the sun on the screen.
static void disc(const struct canvas *c, float az, float alt, float radius, colour col, int moon, float ax, float ay)
{
	float mx = az / c->dpp - c->left, my = c->h - alt / c->dpp;
	float ce = cosf(c->sky->elongation), se = sinf(c->sky->elongation), night = c->sky->night;
	for (int y = maxf(my - radius - 1, 0); y < minf(my + radius + 2, c->h); y++)
		for (int x = maxf(mx - radius - 1, 0); x < minf(mx + radius + 2, c->w); x++) {
			bytes *p = c->px + (size_t)y * c->w + x;
			float u = (x - mx) / radius, v = (y - my) / radius, r2 = u * u + v * v;
			float cover = clampf((1 - sqrtf(r2)) * radius + 0.5f, 0, 1), shade = 1;
			if (moon) {
				// The disc is a lit sphere: z points at the viewer.
				float z = sqrtf(maxf(0, 1 - r2)), day = smooth(-0.1f, 0.15f, (u * ax + v * ay) * se - z * ce);
				float seas = 1 - 0.35f * smooth(-0.1f, 0.3f, noise((vf){ 0 } + u * 1.7f + 5, (vf){ 0 } + v * 1.7f + 9, 0)[0]);
				shade = day * seas * (0.7f + 0.3f * z) * (0.5f + 0.5f * night) + (1 - day) * 0.05f * night;
			}
			colour under = __builtin_convertvector(*p, colour);
			under += (col - under) * cover * shade * (under[3] / 253);
			under[3] = (*p)[3] * (1 - cover); // no star shines through
			*p = __builtin_convertvector(under, bytes);
		}
}

// A quadratic B-spline through the levels of three nodes, so that the grid
// leaves no creases. f counts eighths of a cell. All sums fit in 16 bits.
static inline vs bend(vs a, vs b, vs c, vs f)
{
	vs p = (a * (8 - f) + b * (8 + f)) >> 2, q = (b * (16 - f) + c * f) >> 2;
	return (p * (8 - f) + q * f) >> 5;
}

// Draws the frame for time t into w*h pixels. x0 is the logical x of the left
// edge, counted from the centre of the desktop. step is logical pixels per
// pixel and deg is degrees per logical pixel. Because all monitors share these
// units, the picture continues across them.
static void render(bytes *px, int w, int h, double x0, double step, double deg, double t)
{
	// White noise minus its 3x3 mean: fine grain with a deviation of half a
	// level, which hides 8-bit steps. The four channels share it, so it has no
	// colour. The 0.5 makes the truncation to bytes round.
	static vs dither[DITHER][DITHER / 4];
	if (dither[0][0][0] == 0)
		for (int i = 0; i < DITHER * DITHER * 4; i++) {
			int x = i / 4 % DITHER, y = i / 4 / DITHER;
			float mean = 0, mid = hash((y + 1) % DITHER * DITHER + (x + 1) % DITHER + 1) * 0x1p-32f;
			for (int j = 0; j < 9; j++)
				mean += hash((y + j / 3) % DITHER * DITHER + (x + j % 3) % DITHER + 1) * 0x1p-32f / 9;
			dither[y][x / 4][i % 16] = (int)(256 * (0.5f + 1.84f * (mid - mean)));
		}

	struct sky s;
	light_at(t, &s);
	struct canvas c = { px, w, h, x0 / step, step * deg, &s };

	// The sky and the clouds run on a coarse grid and the per-pixel pass
	// interpolates. A node is in the middle of its cell. Only three rows exist
	// at a time. The first LANES nodes are left of the frame, because the
	// spline and the slope of a cloud need neighbours.
	int n = (w / CELL_W + 2 + LANES - 1) / LANES + 1, wide = 2 * n * LANES;
	vf *mem = aligned_alloc(sizeof(vf), (10 * n + 3 * wide) * sizeof(vf));
	memset(mem, 0, 8 * n * sizeof(vf));
	struct grid g = { n, mem, mem + n, mem + 2 * n, mem + 3 * n, mem + 4 * n, mem + 5 * n, mem + 6 * n, mem + 7 * n };
	int64_t *node = (int64_t *)(mem + 8 * n) + LANES;
	vs *last = (vs *)(mem + 10 * n), *row = last + wide, *next = row + wide;
	for (int i = 0; i < n * LANES; i++) {
		float az = (c.left + (i - LANES + 0.5f) * CELL_W) * c.dpp, sun = remainderf(az - s.sun_az, 360), moon = remainderf(az - s.moon_az, 360);
		((float *)g.sine)[i] = sinf(az / DEG);
		((float *)g.cosine)[i] = cosf(az / DEG);
		((float *)g.sun2)[i] = sun * sun;
		((float *)g.moon2)[i] = moon * moon;
		((float *)g.across)[i] = -sinf(sun / DEG);
		((float *)g.along)[i] = cosf(sun / DEG);
	}
	g.drift = fmod(t / 2400, 1024);
	g.gap = 0.16f + 0.06f * s.night - 0.3f * noise((vf){ 0 } + (float)fmod(t / 14400, 256), (vf){ 0 } + 3.5f, 0)[0];
	g.turn = (int64_t)(t * (0x1p32 / 14400));

	const vs far = { 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3 };
	for (int y = -3 * CELL_H; y < h; y += CELL_H) {
		sky_row(&s, &g, (h - y - 1.5f * CELL_H) * c.dpp, h * c.dpp, CELL_W * c.dpp, (vl *)(mem + 8 * n));
		vs *done = last;
		last = row;
		row = next;
		next = done;
		for (int i = 0; i * CELL_W < w; i++) {
			vs a = (vs)((vl){ 0 } + node[i - 1]), b = (vs)((vl){ 0 } + node[i]), c = (vs)((vl){ 0 } + node[i + 1]);
			next[2 * i] = bend(a, b, c, far);
			next[2 * i + 1] = bend(a, b, c, far + 4);
		}
		for (uint16_t k = 0; k < CELL_H && y + k < h && y >= 0; k++) {
			const uint16_t up = (CELL_H - k) * (CELL_H - k), down = k * k, mid = 2 * CELL_H * CELL_H - up - down;
			const vs *grain = dither[(y + k) % DITHER];
			for (int i = 0; i * 4 < w; i += 2) {
				vs a = last[i] * up + row[i] * mid + next[i] * down + grain[i % (DITHER / 4)];
				vs b = last[i + 1] * up + row[i + 1] * mid + next[i + 1] * down + grain[i % (DITHER / 4) + 1];
				// The high byte of each level. The end of a row spills into
				// the next one, which is not drawn yet.
				*(bytes8 *)(px + (size_t)(y + k) * w + i * 4) = __builtin_shufflevector(
					(bytes8)a, (bytes8)b, 1, 3, 5, 7, 9, 11, 13, 15, 17, 19, 21, 23, 25, 27, 29, 31, 33, 35, 37, 39, 41,
					43, 45, 47, 49, 51, 53, 55, 57, 59, 61, 63);
			}
		}
	}
	free(mem);

	float ax = remainderf(s.sun_az - s.moon_az, 360), ay = s.moon_alt - s.sun_alt, len = hypotf(ax, ay) + 1e-6f;
	float high = smooth(0, 14, s.sun_alt);
	disc(&c, s.sun_az, s.sun_alt, 0.019f * h, (colour){ 170 + 80 * high, 236 + 16 * high, 253 }, 0, 0, 0);
	disc(&c, s.moon_az, s.moon_alt, 0.016f * h, (colour){ 226, 240, 245 }, 1, ax / len, ay / len);
	if (s.night > 0)
		stars_over(&c);
}

// ---------------------------------------------------------------- wayland --

struct output {
	struct output *next;
	uint32_t name;
	struct wl_output *wl;
	struct wl_surface *surface;
	struct zwlr_layer_surface_v1 *layer;
	struct wp_viewport *viewport;
	struct wl_callback *frame;
	int32_t x, y, transform, mode_w, mode_h; // from the compositor
	int32_t lw, lh;                          // configured logical size; 0 before
	int dirty;
};

// The layer-shell tables point at the popup interface of xdg-shell, which
// tinysky never uses.
const struct wl_interface xdg_popup_interface;

static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct zwlr_layer_shell_v1 *layer_shell;
static struct wp_viewporter *viewporter;
static struct output *outputs;

static void die(const char *msg)
{
	perror(msg);
	exit(1);
}

static void buffer_release(void *data, struct wl_buffer *buffer)
{
	wl_buffer_destroy(buffer);
}

static const struct wl_buffer_listener buffer_listener = { buffer_release };

static void try_render(struct output *o);

static void frame_done(void *data, struct wl_callback *cb, uint32_t time)
{
	struct output *o = data;
	wl_callback_destroy(cb);
	o->frame = NULL;
	try_render(o);
}

static const struct wl_callback_listener frame_listener = { frame_done };

// Draws a frame if the output wants one. A pending frame callback means that
// the compositor did not show the last frame yet: the monitor is off or the
// wallpaper is hidden. The draw then waits for the callback.
static void try_render(struct output *o)
{
	if (!o->dirty || !o->lw || !o->mode_w || o->frame)
		return;
	int w = o->mode_w / DOWN, h = o->mode_h / DOWN;
	if (o->transform & 1) {
		w = o->mode_h / DOWN;
		h = o->mode_w / DOWN;
	}
	size_t size = (size_t)w * h * 4 + SPILL;
	int fd = memfd_create("tinysky", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, size) < 0)
		die("memfd");
	bytes *px = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (px == MAP_FAILED)
		die("mmap");
	// MAP_POPULATE maps a shared page read-only, so the first write to it
	// faults again. This call maps the pages for writing. It is only a hint.
	madvise(px, size, MADV_POPULATE_WRITE);
	// The desktop is the span of all monitors. Its centre faces the equator.
	int32_t x0 = o->x, x1 = o->x + o->lw;
	for (struct output *p = outputs; p; p = p->next)
		if (p->lw) {
			x0 = p->x < x0 ? p->x : x0;
			x1 = p->x + p->lw > x1 ? p->x + p->lw : x1;
		}
	struct timespec now;
	clock_gettime(CLOCK_REALTIME, &now);
	render(px, w, h, o->x - (x0 + x1) / 2.0, (double)o->lw / w, FOV / (x1 - x0), now.tv_sec);

	// The buffer now belongs to the compositor, which releases it when the
	// next frame replaces it. This process keeps no pixel memory.
	struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
	struct wl_buffer *buffer = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, WL_SHM_FORMAT_XRGB8888);
	wl_shm_pool_destroy(pool);
	munmap(px, size);
	close(fd);
	wl_buffer_add_listener(buffer, &buffer_listener, NULL);

	wp_viewport_set_destination(o->viewport, o->lw, o->lh);
	wl_surface_attach(o->surface, buffer, 0, 0);
	wl_surface_damage_buffer(o->surface, 0, 0, w, h);
	o->frame = wl_surface_frame(o->surface);
	wl_callback_add_listener(o->frame, &frame_listener, o);
	wl_surface_commit(o->surface);
	o->dirty = 0;
}

static void unmap(struct output *o)
{
	if (o->frame)
		wl_callback_destroy(o->frame);
	if (o->surface) {
		wp_viewport_destroy(o->viewport);
		zwlr_layer_surface_v1_destroy(o->layer);
		wl_surface_destroy(o->surface);
	}
	o->frame = NULL;
	o->surface = NULL;
	o->lw = 0;
}

static void layer_configure(void *data, struct zwlr_layer_surface_v1 *layer, uint32_t serial, uint32_t w, uint32_t h)
{
	struct output *o = data;
	zwlr_layer_surface_v1_ack_configure(layer, serial);
	o->lw = w;
	o->lh = h;
	o->dirty = 1;
	try_render(o);
}

static void layer_closed(void *data, struct zwlr_layer_surface_v1 *layer)
{
	unmap(data);
}

static const struct zwlr_layer_surface_v1_listener layer_listener = { layer_configure, layer_closed };

static void output_geometry(void *data, struct wl_output *wl, int32_t x, int32_t y, int32_t pw, int32_t ph,
                            int32_t subpixel, const char *make, const char *model, int32_t transform)
{
	struct output *o = data;
	o->x = x;
	o->y = y;
	o->transform = transform;
}

static void output_mode(void *data, struct wl_output *wl, uint32_t flags, int32_t w, int32_t h, int32_t refresh)
{
	struct output *o = data;
	if (flags & WL_OUTPUT_MODE_CURRENT) {
		o->mode_w = w;
		o->mode_h = h;
	}
}

static void output_done(void *data, struct wl_output *wl)
{
	struct output *o = data;
	if (!o->surface) {
		o->surface = wl_compositor_create_surface(compositor);
		o->viewport = wp_viewporter_get_viewport(viewporter, o->surface);
		o->layer = zwlr_layer_shell_v1_get_layer_surface(layer_shell, o->surface, o->wl,
		                                                 ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND, "tinysky");
		zwlr_layer_surface_v1_add_listener(o->layer, &layer_listener, o);
		zwlr_layer_surface_v1_set_anchor(o->layer, 15); // all four edges
		zwlr_layer_surface_v1_set_exclusive_zone(o->layer, -1);
		wl_surface_commit(o->surface);
		return;
	}
	o->dirty = 1;
	try_render(o);
}

static void output_scale(void *data, struct wl_output *wl, int32_t factor)
{
}

static const struct wl_output_listener output_listener = { output_geometry, output_mode, output_done, output_scale };

static void global_add(void *data, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t version)
{
	if (!strcmp(iface, wl_compositor_interface.name))
		compositor = wl_registry_bind(reg, name, &wl_compositor_interface, 4);
	else if (!strcmp(iface, wl_shm_interface.name))
		shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
	else if (!strcmp(iface, zwlr_layer_shell_v1_interface.name))
		layer_shell = wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface, 1);
	else if (!strcmp(iface, wp_viewporter_interface.name))
		viewporter = wl_registry_bind(reg, name, &wp_viewporter_interface, 1);
	else if (!strcmp(iface, wl_output_interface.name)) {
		struct output *o = calloc(1, sizeof *o);
		o->name = name;
		o->wl = wl_registry_bind(reg, name, &wl_output_interface, 2);
		wl_output_add_listener(o->wl, &output_listener, o);
		o->next = outputs;
		outputs = o;
	}
}

static void global_remove(void *data, struct wl_registry *reg, uint32_t name)
{
	for (struct output **p = &outputs; *p; p = &(*p)->next) {
		struct output *o = *p;
		if (o->name != name)
			continue;
		*p = o->next;
		unmap(o);
		wl_output_destroy(o->wl);
		free(o);
		return;
	}
}

static const struct wl_registry_listener registry_listener = { global_add, global_remove };

int main(int argc, char **argv)
{
	if (argc != 3 && argc != 6) {
		fprintf(stderr, "usage: %s LAT LON [W H EPOCH]\n", argv[0]);
		return 2;
	}
	lat = atof(argv[1]);
	lon = atof(argv[2]);
	if (argc == 6) {
		int w = atoi(argv[3]) / DOWN, h = atoi(argv[4]) / DOWN;
		bytes *px = malloc((size_t)w * h * 4 + SPILL);
		render(px, w, h, -w * DOWN / 2.0, DOWN, FOV / (w * DOWN), atof(argv[5]));
		printf("P6 %d %d 255\n", w, h);
		for (int i = 0; i < w * h; i++)
			fwrite((uint8_t[]){ px[i][2], px[i][1], px[i][0] }, 1, 3, stdout);
		return 0;
	}

	struct wl_display *display = wl_display_connect(NULL);
	if (!display)
		die("wl_display_connect");
	struct wl_registry *registry = wl_display_get_registry(display);
	wl_registry_add_listener(registry, &registry_listener, NULL);
	wl_display_roundtrip(display);
	if (!compositor || !shm || !layer_shell || !viewporter) {
		fprintf(stderr, "compositor lacks wl_shm, wlr-layer-shell or viewporter\n");
		return 1;
	}

	// CLOCK_BOOTTIME counts suspend, so a tick fires directly after resume.
	int timer = timerfd_create(CLOCK_BOOTTIME, TFD_CLOEXEC);
	struct itimerspec tick = { { TICK_S, 0 }, { TICK_S, 0 } };
	if (timer < 0 || timerfd_settime(timer, 0, &tick, NULL) < 0)
		die("timerfd");

	struct pollfd fds[2] = { { wl_display_get_fd(display), POLLIN, 0 }, { timer, POLLIN, 0 } };
	for (;;) {
		while (wl_display_prepare_read(display) != 0)
			wl_display_dispatch_pending(display);
		wl_display_flush(display);
		if (poll(fds, 2, -1) < 0) {
			wl_display_cancel_read(display);
			continue;
		}
		if (fds[0].revents & POLLIN)
			wl_display_read_events(display);
		else
			wl_display_cancel_read(display);
		if (wl_display_dispatch_pending(display) < 0 || fds[0].revents & (POLLERR | POLLHUP))
			return 1;
		if (fds[1].revents & POLLIN) {
			uint64_t expirations;
			if (read(timer, &expirations, sizeof expirations) < 0)
				die("timerfd read");
			for (struct output *o = outputs; o; o = o->next) {
				o->dirty = 1;
				try_render(o);
			}
		}
	}
}
