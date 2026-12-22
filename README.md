# tinysky

A Wayland wallpaper of the real sky for your location. It draws the sun, the
moon, the stars and clouds on the CPU, one frame each 10 seconds. It is one C
file and it uses no GPU.

![golden hour](docs/golden.png)

| ![dusk with a crescent moon](docs/dusk.png) | ![the Milky Way at night](docs/night.png) |
|:---:|:---:|
| dusk, 3 days after new moon | the summer Milky Way from 30° north |

## What is real

The positions are astronomy. The colours and the clouds are an artist's model.

| Part | Source | Accuracy |
|---|---|---|
| Sun position | Low-precision almanac formula | About 0.01° |
| Moon position | Short series, with parallax | About 0.3° |
| Moon phase and tilt | Angle between sun and moon, on a lit sphere | Real |
| 1630 bright stars | Yale Bright Star Catalogue, to magnitude 5.0 | Real positions, magnitudes and colours |
| Milky Way | A glow and a dust lane along the real galactic plane | Real place, invented detail |
| Faint stars | A hash, denser where the Milky Way is bright | Invented, but fixed to the sky |
| Sky colour | 7 hand-picked colour sets, by sun altitude | Not physical |
| Clouds | Noise that drifts with the time, lit from the real sun direction | Not weather |

## Install

With Nix:

```sh
nix run github:0xPD33/tinysky -- 48.85 2.35
```

With make, you need `wayland`, `wayland-protocols`, `wlr-protocols`,
`wayland-scanner` and `pkg-config`:

```sh
make
make install PREFIX=~/.local
```

The default flags need an x86-64 CPU with AVX2. For a different CPU, set
`CFLAGS`, for example `make CFLAGS=-O2`. The code needs gcc 12 or later for its
vector types. I tested only gcc with glibc.

## Use

```sh
tinysky LAT LON
```

`LAT` and `LON` are degrees. South and west are negative.

The compositor must have `wlr-layer-shell` and `wp_viewporter`. I tested niri
and sway.

All monitors together show 190° of horizon, and the picture continues from one
monitor to the next. The centre of the desktop faces the equator: south in the
northern hemisphere, north in the southern hemisphere. The bottom edge of the
screen is the horizon.

To start it with the session, use a systemd user service:

```ini
[Unit]
Description=tinysky wallpaper
PartOf=graphical-session.target
After=graphical-session.target

[Service]
ExecStart=%h/.local/bin/tinysky 48.85 2.35
Restart=on-failure

[Install]
WantedBy=graphical-session.target
```

In niri, this rule keeps the wallpaper in place when you change the workspace:

```kdl
layer-rule {
    match namespace="^tinysky$"
    place-within-backdrop true
}
```

### Write a frame to a file

With 5 arguments, tinysky writes one frame to stdout as PPM and stops. `W` and
`H` are the size of the desktop in pixels. `EPOCH` is the Unix time.

```sh
tinysky 48.85 2.35 3840 1080 1796398560 | ffmpeg -f ppm_pipe -i - golden.png
```

This command made the first image on this page. The image is half the given
size, because tinysky draws at half resolution.

## How it works

1. A timer fires each 10 seconds. The sky turns 0.04° in that time, which is
   less than one pixel.
2. tinysky computes the directions of the sun and the moon, and a rotation
   matrix from star coordinates to the view.
3. It computes the sky colour and the clouds on a grid of 8×4 pixel cells, 8
   cells at a time. The slope of a cloud toward the sun gives its light and
   shadow.
4. A quadratic B-spline gives the colour of each pixel, so the grid leaves no
   edges. A fine dither hides the 8-bit colour steps. The unused fourth byte of
   a pixel holds how much light the clouds let through.
5. It draws the sun, the moon and the stars behind the clouds. The stars come
   out when the sun is between 4° and 14° below the horizon, the bright ones
   first.
6. It gives the buffer to the compositor, which scales it to the monitor.
   tinysky keeps no pixel memory.

Azimuth maps to x and altitude maps to y, both linear. This is a flat map of
the sky, not a camera lens.

## Cost

On a Ryzen 9 9950X3D, tinysky draws one frame for a 4K monitor in about 1.2 ms
by day and 1.5 ms at night. The kernel needs about 1 ms more to supply the
memory for the frame. The total is less than 0.03% of one core.

The process uses about 3 MB of memory, and 0.25 MB of that is its own data. The
rest is shared libraries. The program file is 51 kB. tinysky does not draw while
a monitor is off.

## Limits

- No atmosphere model: no scattering, no refraction. The twilight colours come
  from a table.
- The sun and the moon are larger than in the real sky.
- Star brightness is compressed, so that faint stars stay visible.
- No planets, no weather, no ground.
- The star positions are for the year 2000. Precession moved the stars about
  0.37° by 2026.
- The view covers 95° each side of the equator direction. In summer at middle
  latitudes, the sun rises and sets outside it.
- On one 16:9 monitor the frame is 107° tall. The part above the zenith shows
  the sky behind you, and the map stretches it near the zenith.
- The clouds jump to a new pattern once in 28 days.
- sway reports position 0 for each monitor, so each one shows the full 190°
  there.
- `FOV`, the tick time and the resolution divisor are constants in
  `tinysky.c`. There is no config file.

## Credits

The star table comes from the Yale Bright Star Catalogue, 5th revised edition
(Hoffleit and Warren, 1991).

## Licence

MIT. See [LICENSE](LICENSE).
