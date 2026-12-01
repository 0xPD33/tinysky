// bg-thingy: a wallpaper of the real sky, drawn on the CPU, one frame per tick.
//
//   bg-thingy LAT LON               run as a Wayland background layer
//   bg-thingy LAT LON W H EPOCH     write the buffer for a W*H monitor to
//                                   stdout as PPM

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

// glibc has AVX2 versions of these two in libmvec. math.h declares them only
// under -ffast-math. With this attribute gcc calls them from a vector loop.
float powf(float, float) __attribute__((simd("notinbranch")));
float expf(float) __attribute__((simd("notinbranch")));

// Seconds between frames. The sky turns 0.04 degrees in this time, which is
// less than one buffer pixel, so the stars do not jump.
#define TICK_S 10
#define CELL 8         // pixels per cell of the coarse colour grid
#define DITHER 128     // side of the dither tile; a multiple of CELL
// Screen pixels per buffer pixel. The compositor scales the buffer up. At 1 a
// 4K frame stalls niri for 4 ms, at 2 for 1.5 ms, and only detail finer than
// 2 pixels is lost.
#define DOWN 2
#define FOV 190.0      // degrees of horizon across the whole desktop
#define BANDS 60       // bands of declination that hold the faint stars
#define DUST 20        // faint star candidates in each cell of a band
#define DRIFT_S 5400.0 // seconds per noise unit of cloud change
#define DEG 57.29578f

static double lat, lon;

// ------------------------------------------------------------------ noise --

static float lattice(int x, int y, int z)
{
	uint32_t h = (uint32_t)x * 0x8da6b343u ^ (uint32_t)y * 0xd8163841u ^ (uint32_t)z * 0xcb1ab31fu;
	h ^= h >> 15;
	h *= 0x2c1b3c6du;
	h ^= h >> 12;
	h *= 0x297a2d39u;
	h ^= h >> 15;
	return (h >> 8) * (1.0f / 16777216.0f);
}

static float fade(float t)
{
	return t * t * t * (t * (t * 6 - 15) + 10);
}

// Value noise in [0, 1) at (xi + x, y, zi + z). The caller gives fz, the faded
// z. The code has no loop and no array, so that gcc can vectorise a loop of
// calls.
static inline __attribute__((always_inline)) float noise_at(int xi, double x, float y, int zi, float fz)
{
	double xf = floor(x);
	int yi = (int)floorf(y);
	xi += (int)xf;
	float fx = fade((float)(x - xf)), fy = fade(y - yi);
	float a = lattice(xi, yi, zi), b = lattice(xi + 1, yi, zi);
	float c = lattice(xi, yi + 1, zi), d = lattice(xi + 1, yi + 1, zi);
	a += (b - a) * fx;
	c += (d - c) * fx;
	float near = a + (c - a) * fy;
	a = lattice(xi, yi, zi + 1), b = lattice(xi + 1, yi, zi + 1);
	c = lattice(xi, yi + 1, zi + 1), d = lattice(xi + 1, yi + 1, zi + 1);
	a += (b - a) * fx;
	c += (d - c) * fx;
	return near + (a + (c - a) * fy - near) * fz;
}

// x and z are double: they carry the Unix time.
static inline __attribute__((always_inline)) float noise(double x, float y, double z)
{
	double xf = floor(x), zf = floor(z);
	return noise_at((int)xf, x - xf, y, (int)zf, fade((float)(z - zf)));
}

// Three octaves of noise at (x[i] + tx, y[i], tz) for a row of n points. tx
// and tz carry the Unix time. Their whole parts leave the loop here, so that
// the loop works on small numbers.
static void fbm_row(int n, const float *x, const float *y, double tx, double tz, float *out)
{
	double x1 = floor(tx), x2 = floor(tx * 2), x4 = floor(tx * 4);
	double z1 = floor(tz), z2 = floor(tz * 2), z4 = floor(tz * 4);
	double f1 = tx - x1, f2 = tx * 2 - x2, f4 = tx * 4 - x4;
	float g1 = fade((float)(tz - z1)), g2 = fade((float)(tz * 2 - z2)), g4 = fade((float)(tz * 4 - z4));
	for (int i = 0; i < n; i++) {
		float a = noise_at((int)x1, x[i] + f1, y[i], (int)z1, g1);
		float b = noise_at((int)x2, x[i] * 2 + f2, y[i] * 2, (int)z2, g2);
		float c = noise_at((int)x4, x[i] * 4 + f4, y[i] * 4, (int)z4, g4);
		out[i] = (a * 4 + b * 2 + c) / 7;
	}
}

// fminf and fmaxf are library calls, which also stop loops from vectorising.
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
	return x < a ? a : x > b ? b : x;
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

// -------------------------------------------------------------------- sky --

// North pole and centre of the galaxy, as equatorial unit vectors.
static const float galaxy_pole[3] = { -0.8676661f, -0.1980764f, 0.4559838f };
static const float galaxy_centre[3] = { -0.0548755f, -0.8734371f, -0.4838350f };

struct sky {
	// Turns an equatorial unit vector into right, forward, up for a viewer
	// who faces the equator.
	float rot[3][3];
	float sun[3], moon[3]; // right, forward, up
	float elongation;      // angle between sun and moon, radians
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

	float se[3], me[3];
	ecliptic(sl, 0, eps, se);
	ecliptic(ml, mb, eps, me);
	s->elongation = acosf(clampf(dot(se, me), -1, 1));
	rotate(s->rot, se, s->sun);
	rotate(s->rot, me, s->moon);
	// The moon is 60.3 Earth radii away, so the viewer sees it lower than
	// the centre of the Earth does.
	s->moon[2] -= 1 / 60.3f;
	float len = sqrtf(dot(s->moon, s->moon));
	for (int i = 0; i < 3; i++)
		s->moon[i] /= len;
}

// Colours by sun altitude. glow is light added toward the sun.
static const struct {
	float alt;
	uint32_t zenith, horizon, glow, cloud;
} keys[] = {
	{ -18, 0x060a1e, 0x1a2850, 0x000000, 0x222a44 }, // night
	{ -10, 0x081030, 0x20306a, 0x1a1830, 0x262e52 }, // blue hour
	{ -5, 0x0e1838, 0x3e4478, 0x9a4a48, 0x4a4060 },
	{ -1, 0x1a2a58, 0x7a6488, 0xf07038, 0xb46a6a },  // sunrise and sunset
	{ 3, 0x2a4a80, 0xa8a0a8, 0xf0a050, 0xf0b088 },   // golden hour
	{ 10, 0x2c5a98, 0x9cbcd8, 0x9a9070, 0xf0ece8 },
	{ 40, 0x28589c, 0x8cb4d8, 0x607080, 0xffffff },  // midday
};
#define NKEYS (int)(sizeof keys / sizeof *keys)

// One frame's light, in linear colour.
struct light {
	struct sky sky;
	float zenith[3], horizon[3], glow[3], cloud[3];
	float sunaz, sunalt; // degrees; azimuth is from the view direction
	float night;         // 0 in daylight, 1 when the stars are out
	float moonlight;
};

static void mix_hex(uint32_t a, uint32_t b, float f, float out[3])
{
	for (int c = 0; c < 3; c++) {
		float x = powf(((a >> (16 - 8 * c)) & 255) / 255.0f, 2.2f);
		float y = powf(((b >> (16 - 8 * c)) & 255) / 255.0f, 2.2f);
		out[c] = x + (y - x) * f;
	}
}

static void light_at(double t, struct light *l)
{
	look(t, &l->sky);
	l->sunaz = atan2f(l->sky.sun[0], l->sky.sun[1]) * DEG;
	l->sunalt = asinf(l->sky.sun[2]) * DEG;
	int i = 0;
	while (i < NKEYS - 2 && l->sunalt > keys[i + 1].alt)
		i++;
	float f = clampf((l->sunalt - keys[i].alt) / (keys[i + 1].alt - keys[i].alt), 0, 1);
	mix_hex(keys[i].zenith, keys[i + 1].zenith, f, l->zenith);
	mix_hex(keys[i].horizon, keys[i + 1].horizon, f, l->horizon);
	mix_hex(keys[i].glow, keys[i + 1].glow, f, l->glow);
	mix_hex(keys[i].cloud, keys[i + 1].cloud, f, l->cloud);
	l->night = smooth(-4, -14, l->sunalt);
	float lit = (1 - cosf(l->sky.elongation)) / 2;
	l->moonlight = lit * smooth(-2, 15, asinf(l->sky.moon[2]) * DEG) * l->night;
}

// A grid column and a grid row. The angles are in degrees. The sky grid needs
// their sines and cosines at every node, so each is worked out once.
struct heading {
	float az, sin, cos;
};

struct height {
	float alt, sin, cos;
	float thin; // how much of the horizon colour shows
};

static struct height height_at(float alt)
{
	return (struct height){ alt, sinf(alt / DEG), cosf(alt / DEG), expf(-maxf(alt, 0) / 9) };
}

// Clear-sky colour in a direction. Returns how near the direction is to the
// sun, from 0 to 1.
static float sky_colour(const struct light *l, const struct heading *a, const struct height *e, float lin[3])
{
	float da = a->az - l->sunaz, db = e->alt - l->sunalt;
	if (da > 180)
		da -= 360;
	else if (da < -180)
		da += 360;
	float lobe = 1 / (1 + da * da / 900 + db * db / 100);
	lobe *= sqrtf(lobe);
	for (int c = 0; c < 3; c++)
		lin[c] = l->zenith[c] + (l->horizon[c] - l->zenith[c]) * e->thin + l->glow[c] * lobe;
	if (l->night > 0) {
		static const float moon_tint[3] = { 0.0012f, 0.0016f, 0.0026f }, milk[3] = { 0.0058f, 0.0062f, 0.0078f };
		float d[3] = { e->cos * a->sin, e->cos * a->cos, e->sin }, q[3];
		for (int i = 0; i < 3; i++)
			q[i] = l->sky.rot[0][i] * d[0] + l->sky.rot[1][i] * d[1] + l->sky.rot[2][i] * d[2];
		float b = dot(q, galaxy_pole);
		float band = expf(-b * b / 0.03f) * (0.45f + 0.55f * maxf(0, dot(q, galaxy_centre))) *
		             (0.4f + 1.2f * noise(q[0] * 6, q[1] * 6, q[2] * 6));
		band *= l->night * smooth(0, 12, e->alt);
		for (int c = 0; c < 3; c++)
			lin[c] += milk[c] * band + moon_tint[c] * l->moonlight;
	}
	return lobe;
}

static float encode(float lin)
{
	return 2 + powf(clampf(lin, 0, 1), 1 / 2.2f) * 251; // headroom for the dither
}

// ---------------------------------------------------------------- drawing --

struct canvas {
	uint32_t *px;
	int w, h;
	float left;        // column of the left edge, counted from the desktop centre
	float hor;         // row of the horizon: the bottom edge of the frame
	float dpp;         // degrees per pixel
	const float *cloud; // cloud cover at each grid node
	int gw;
	float moon_x, moon_y, moon_r;
	const struct light *light;
};

static void add(uint32_t *p, float level, const float tint[3])
{
	uint32_t out = 0;
	for (int c = 0; c < 3; c++) {
		uint32_t v = ((*p >> (16 - 8 * c)) & 255) + (uint32_t)(level * tint[c]);
		out |= (v > 255 ? 255 : v) << (16 - 8 * c);
	}
	*p = out;
}

// Brightness of a star in a clear sky. Bright stars come out first in
// twilight.
static float star_level(float mag, float night)
{
	return 900 * powf(10, -0.2f * mag) * night - (1 - night) * 60;
}

// Draws one star, given as an equatorial unit vector. bv is its B-V colour.
static void star(const struct canvas *c, const float e[3], float mag, float bv)
{
	float v[3];
	rotate(c->light->sky.rot, e, v);
	if (v[2] <= 0 || v[1] < -0.1f)
		return;
	// Haze and cloud only dim a star, so one that is too faint stops here.
	float level = star_level(mag, c->light->night);
	if (level < 1)
		return;
	float alt = asinf(v[2]) * DEG;
	float x = atan2f(v[0], v[1]) * DEG / c->dpp - c->left, y = c->hor - alt / c->dpp;
	if (x < 0 || x >= c->w - 1 || y < 0 || y >= c->h - 1)
		return;
	int xi = x, yi = y;
	float dx = x - c->moon_x, dy = y - c->moon_y;
	if (dx * dx + dy * dy < c->moon_r * c->moon_r)
		return;
	float cloud = c->cloud[(yi / CELL + 1) * c->gw + xi / CELL + 1];
	level *= smooth(-0.5f, 10, alt) * (1 - cloud) * (1 - cloud);
	if (level < 1)
		return;
	float warm = clampf((bv + 0.3f) / 1.9f, 0, 1);
	float tint[3] = { 0.70f + 0.30f * smooth(0, 0.35f, warm), 0.80f + 0.20f * smooth(0, 0.35f, warm) - 0.18f * smooth(0.35f, 1, warm),
		          1 - 0.40f * smooth(0.35f, 1, warm) };
	if (mag >= 3) {
		float fx = x - xi, fy = y - yi;
		uint32_t *p = c->px + (size_t)yi * c->w + xi;
		add(p, level * (1 - fx) * (1 - fy), tint);
		add(p + 1, level * fx * (1 - fy), tint);
		add(p + c->w, level * (1 - fx) * fy, tint);
		add(p + c->w + 1, level * fx * fy, tint);
		return;
	}
	float sigma = 0.7f + 0.2f * (3 - mag);
	int r = (int)(sigma * 2.5f) + 1;
	for (int j = yi - r; j <= yi + r; j++)
		for (int i = xi - r; i <= xi + r; i++) {
			if (i < 0 || i >= c->w || j < 0 || j >= c->h)
				continue;
			float d2 = (i - x) * (i - x) + (j - y) * (j - y);
			add(c->px + (size_t)j * c->w + i, minf(level, 255) * expf(-d2 / (2 * sigma * sigma)), tint);
		}
}

static void stars_over(const struct canvas *c)
{
	for (size_t i = 0; i < sizeof stars / sizeof *stars; i++) {
		float ra = stars[i].ra * (float)(2 * M_PI / 65536), dec = stars[i].dec * (float)(M_PI / 2 / 32767);
		float e[3] = { cosf(dec) * cosf(ra), cosf(dec) * sinf(ra), sinf(dec) };
		star(c, e, stars[i].mag / 20.0f, stars[i].bv / 50.0f);
	}

	// Faint stars are not in the table. They come from a hash, crowd toward
	// the plane of the galaxy, and turn with the real ones. The sphere is cut
	// into cells of about 3 by 3 degrees with DUST candidates each, so that
	// only the cells in view cost time.
	if (star_level(5, c->light->night) < 1)
		return;
	// The galaxy test of a candidate never changes, so each cell keeps the
	// result as one bit per candidate. Bit 31 marks a cell with a result.
	static uint32_t passed[BANDS * (2 * BANDS + 1)];
	_Static_assert(DUST < 31, "one bit per candidate");
	float az0 = c->left * c->dpp, az1 = (c->left + c->w) * c->dpp, alt1 = c->hor * c->dpp;
	for (int band = 0, first = 0; band < BANDS; band++) {
		float dec0 = (float)M_PI / BANDS * band - (float)M_PI / 2, mid = dec0 + (float)M_PI / BANDS / 2;
		int cells = (int)(2 * BANDS * cosf(mid)) + 1;
		for (int cell = 0; cell < cells; cell++) {
			float ra0 = (float)(2 * M_PI) / cells * cell, ra = ra0 + (float)M_PI / cells;
			float e[3] = { cosf(mid) * cosf(ra), cosf(mid) * sinf(ra), sinf(mid) }, v[3];
			rotate(c->light->sky.rot, e, v);
			// A cell reaches at most 2.5 degrees from its centre.
			if (v[2] < -0.044f)
				continue;
			float alt = asinf(v[2]) * DEG, az = atan2f(v[0], v[1]) * DEG, wide = 2.5f / maxf(cosf(alt / DEG), 0.05f);
			if (alt > alt1 + 2.5f || az < az0 - wide || az > az1 + wide)
				continue;
			uint32_t *pass = &passed[first + cell], known = *pass >> 31;
			for (int i = 0; i < DUST; i++) {
				if (known && !(*pass >> i & 1))
					continue;
				int id = band * 512 + cell;
				float dec = dec0 + (float)M_PI / BANDS * lattice(id, i, 1);
				ra = ra0 + (float)(2 * M_PI) / cells * lattice(id, i, 2);
				float d[3] = { cosf(dec) * cosf(ra), cosf(dec) * sinf(ra), sinf(dec) };
				if (!known) {
					float b = dot(d, galaxy_pole);
					if (lattice(id, i, 3) > 0.25f + 0.75f * expf(-b * b / 0.02f))
						continue;
					*pass |= 1u << i;
				}
				star(c, d, maxf(5, 8.4f + 2.2f * log10f(lattice(id, i, 4) + 1e-4f)), lattice(id, i, 5) * 1.4f - 0.2f);
			}
			*pass |= 1u << 31;
		}
		first += cells;
	}
}

// The sun and the moon go into one row of three colour planes.
static void sun_row(float *const plane[3], int w, int y, float sx, float sy, float radius, float alt)
{
	float gr = radius * 1.8f, dy = y - sy, high = smooth(0, 14, alt);
	if (fabsf(dy) > gr * 5)
		return;
	float col[3] = { 253, 150 + 96 * high, 70 + 155 * high };
	int a = (int)maxf(sx - gr * 5, 0), b = (int)minf(sx + gr * 5, w);
	for (int c = 0; c < 3; c++) {
		float *p = plane[c];
		for (int x = a; x < b; x++) {
			float dx = x - sx, halo = 1 / (1 + (dx * dx + dy * dy) / (gr * gr));
			p[x] = minf(p[x] + col[c] * halo * halo * 0.5f, 253);
		}
	}
	if (fabsf(dy) > radius + 1)
		return;
	a = (int)maxf(sx - radius - 1, 0);
	b = (int)minf(sx + radius + 2, w);
	for (int x = a; x < b; x++) {
		float dx = x - sx, cover = clampf(radius - sqrtf(dx * dx + dy * dy) + 0.5f, 0, 1);
		for (int c = 0; c < 3; c++)
			plane[c][x] += (maxf(plane[c][x], 253 - (253 - col[c]) * 0.25f) - plane[c][x]) * cover;
	}
}

// (ax, ay) points from the moon to the sun on the screen.
static void moon_row(float *const plane[3], int w, int y, float mx, float my, float radius, float ax, float ay,
                     float elongation, float night)
{
	static const float col[3] = { 240, 235, 220 }, halo_col[3] = { 0.8f, 0.9f, 1 };
	float gr = radius * 2.2f, dy = y - my;
	if (fabsf(dy) > gr * 5)
		return;
	float glow = 60 * (1 - cosf(elongation)) / 2 * (0.3f + 0.7f * night);
	int a = (int)maxf(mx - gr * 5, 0), b = (int)minf(mx + gr * 5, w);
	for (int c = 0; c < 3; c++) {
		float *p = plane[c];
		for (int x = a; x < b; x++) {
			float dx = x - mx, halo = 1 / (1 + (dx * dx + dy * dy) / (gr * gr));
			p[x] = minf(p[x] + halo_col[c] * glow * halo * halo, 253);
		}
	}
	if (fabsf(dy) > radius + 1)
		return;
	a = (int)maxf(mx - radius - 1, 0);
	b = (int)minf(mx + radius + 2, w);
	for (int x = a; x < b; x++) {
		float dx = x - mx, cover = clampf(radius - sqrtf(dx * dx + dy * dy) + 0.5f, 0, 1);
		if (cover <= 0)
			continue;
		// The disc is a lit sphere: z points at the viewer.
		float u = dx / radius, v = dy / radius, z = sqrtf(maxf(0, 1 - u * u - v * v));
		float day = smooth(-0.1f, 0.1f, (u * ax + v * ay) * sinf(elongation) - z * cosf(elongation));
		float seas = 1 - 0.25f * smooth(0.4f, 0.7f, noise(u * 1.7f + 5, v * 1.7f + 9, 0));
		float shade = day * seas * (0.7f + 0.3f * z) * (0.5f + 0.5f * night) + (1 - day) * 0.04f * night;
		for (int c = 0; c < 3; c++)
			plane[c][x] += (col[c] - plane[c][x]) * cover * shade;
	}
}

// Draws the frame for time t into w*h XRGB pixels. x0 is the logical x of the
// left edge, counted from the centre of the desktop. step is logical pixels
// per pixel and deg is degrees per logical pixel. Because all monitors share
// these units, the picture continues across them.
static void render(uint32_t *px, int w, int h, double x0, double step, double deg, double t)
{
	// White noise minus its 3x3 mean: fine grain with a deviation of half a
	// level, which hides 8-bit steps without a pattern along them. The 0.5
	// makes the truncation below round.
	static float dither[DITHER][DITHER], spline[3][CELL];
	if (dither[0][0] == 0) {
		for (int i = 0; i < CELL; i++) {
			float f = (float)i / CELL;
			spline[0][i] = (1 - f) * (1 - f) / 2;
			spline[1][i] = (1 + 2 * f - 2 * f * f) / 2;
			spline[2][i] = f * f / 2;
		}
		for (int y = 0; y < DITHER; y++)
			for (int x = 0; x < DITHER; x++) {
				float mean = 0;
				for (int i = 0; i < 9; i++)
					mean += lattice((x + i % 3) % DITHER, (y + i / 3) % DITHER, 0) / 9;
				dither[y][x] = 0.5f + 1.84f * (lattice((x + 1) % DITHER, (y + 1) % DITHER, 0) - mean);
			}
	}

	struct light l;
	light_at(t, &l);
	float left = x0 / step, hor = h, dpp = step * deg;

	// The sky has no detail below CELL pixels. Its colour and the clouds run
	// on a coarse grid and the per-pixel pass interpolates. The grid has one
	// extra node before the frame: node (1, 1) is pixel (0, 0). A row has
	// half a cell of padding on each side, so that every cell is whole.
	int gw = w / CELL + 4, gh = h / CELL + 4, wp = w + 2 * CELL;
	float *grid = malloc((size_t)gw * gh * 3 * sizeof *grid);
	float *cloud = malloc((size_t)gw * gh * sizeof *cloud);
	float *edge = malloc((size_t)gw * 3 * sizeof *edge);
	float *row = malloc((size_t)wp * 3 * sizeof *row);
	float *deck = malloc((size_t)gw * 3 * sizeof *deck), *veil = deck + 2 * gw; // deck x, deck y, veil
	struct heading *col = malloc(gw * sizeof *col);
	float *plane[3] = { row + CELL / 2, row + CELL / 2 + wp, row + CELL / 2 + 2 * wp };

	// The clouds lie on a flat deck and shrink toward the horizon.
	for (int gx = 0; gx < gw; gx++) {
		float az = (left + (gx - 1) * CELL) * dpp;
		col[gx] = (struct heading){ az, sinf(az / DEG), cosf(az / DEG) };
	}
	float gap = 0.72f - 0.3f * noise(t / 14400.0, 3, 0);
	for (int gy = 0; gy < gh; gy++) {
		struct height lev = height_at((hor - (gy - 1) * CELL) * dpp);
		float far = lev.cos / (maxf(lev.sin, 0) + 0.12f), rise = smooth(0, 7, lev.alt);
		for (int gx = 0; gx < gw; gx++) {
			deck[gx] = far * col[gx].sin * 3;
			deck[gw + gx] = far * col[gx].cos * 3;
		}
		fbm_row(gw, deck, deck + gw, t / 2400.0, t / DRIFT_S, veil);
		float *o = grid + (size_t)gy * gw * 3;
		for (int gx = 0; gx < gw; gx++) {
			float lin[3], lobe = sky_colour(&l, &col[gx], &lev, lin);
			// Thin at night, so that the stars show.
			float cover = (0.65f - 0.4f * l.night) * smooth(gap, gap + 0.3f, veil[gx]) * rise;
			float thick = 1 - 0.3f * smooth(gap + 0.1f, gap + 0.5f, veil[gx]);
			for (int c = 0; c < 3; c++)
				o[gx * 3 + c] = lin[c] + ((l.cloud[c] + l.glow[c] * lobe * 0.5f) * thick - lin[c]) * cover;
			cloud[gy * gw + gx] = cover;
		}
		// encode has its own loop, so that gcc vectorises it and the loop above.
		for (int i = 0; i < gw * 3; i++)
			o[i] = encode(o[i]);
	}

	float sun_x = l.sunaz / dpp - left, sun_y = hor - l.sunalt / dpp;
	float moon_az = atan2f(l.sky.moon[0], l.sky.moon[1]) * DEG, moon_alt = asinf(l.sky.moon[2]) * DEG;
	float moon_x = moon_az / dpp - left, moon_y = hor - moon_alt / dpp, moon_r = 0.016f * h;
	float ax = remainderf(l.sunaz - moon_az, 360), ay = moon_alt - l.sunalt, alen = sqrtf(ax * ax + ay * ay) + 1e-6f;

	for (int y = 0; y < h; y++) {
		// A quadratic B-spline over three nodes each way, so that the grid
		// leaves no creases in the sky.
		int gy = (y + CELL / 2) / CELL, f = (y + CELL / 2) % CELL;
		const float *g = grid + (size_t)gy * gw * 3;
		for (int i = 0; i < gw * 3; i++)
			edge[i] = g[i] * spline[0][f] + g[gw * 3 + i] * spline[1][f] + g[gw * 6 + i] * spline[2][f];
		for (int i = 0; i * CELL < w + CELL / 2; i++) {
			const float *a = edge + i * 3;
			for (int c = 0; c < 3; c++) {
				float *o = row + c * wp + i * CELL;
				for (int j = 0; j < CELL; j++)
					o[j] = a[c] * spline[0][j] + a[c + 3] * spline[1][j] + a[c + 6] * spline[2][j];
			}
		}
		sun_row(plane, w, y, sun_x, sun_y, 0.019f * h, l.sunalt);
		moon_row(plane, w, y, moon_x, moon_y, moon_r, ax / alen, ay / alen, l.sky.elongation, l.night);

		// One dither value serves all three channels, so the grain has no
		// colour. The sums are positive. The int cast is there because AVX2
		// has no conversion from float to uint32_t.
		uint32_t *out = px + (size_t)y * w;
		for (int xs = 0; xs < w; xs += DITHER) {
			const float *d = dither[y % DITHER], *r = plane[0] + xs, *g = plane[1] + xs, *b = plane[2] + xs;
			int n = w - xs < DITHER ? w - xs : DITHER;
			for (int i = 0; i < n; i++)
				out[xs + i] = (uint32_t)(int)(r[i] + d[i]) << 16 | (uint32_t)(int)(g[i] + d[i]) << 8 | (uint32_t)(int)(b[i] + d[i]);
		}
	}

	if (l.night > 0) {
		struct canvas c = { px, w, h, left, hor, dpp, cloud, gw, moon_x, moon_y, moon_r, &l };
		stars_over(&c);
	}
	free(col);
	free(deck);
	free(cloud);
	free(row);
	free(edge);
	free(grid);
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
	size_t size = (size_t)w * h * 4;
	int fd = memfd_create("bg-thingy", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, size) < 0)
		die("memfd");
	uint32_t *px = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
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
		                                                 ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND, "bg-thingy");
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
		uint32_t *px = malloc((size_t)w * h * 4);
		render(px, w, h, -w * DOWN / 2.0, DOWN, FOV / (w * DOWN), atof(argv[5]));
		printf("P6 %d %d 255\n", w, h);
		for (int i = 0; i < w * h; i++)
			fwrite((uint8_t[]){ px[i] >> 16, px[i] >> 8, px[i] }, 1, 3, stdout);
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
