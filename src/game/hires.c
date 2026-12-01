/* Internal Resolution for Alien Trilogy (Video > Internal Resolution, ini
 * RenderScale).
 *
 * The PC version draws through a software copy of the PlayStation GPU: the
 * game builds packets (POLY_FT4, POLY_F3/G3, TILE, ...) into an ordering
 * table, 4493cc walks it once per frame and calls each packet's handler
 * ([packet+4], eax = packet), and the handlers rasterise into a 320x240
 * 15-bit buffer (64c288 / 671a88, double-buffered by 4ad574) through
 * self-modifying span drawers.  459010 then copies that buffer to the VESA
 * screen (640x480, every pixel doubled).
 *
 * At N x (like a PlayStation emulator's internal resolution) the whole frame
 * is rasterised into an N x buffer instead:
 *   - the viewport block (base 4ad58c, pitch 800198, size 800294 x 80029c,
 *     clip 4ad548 / 4ad54c) describes the N x buffer: 447324 (full view) and
 *     447044 (view shrunk with keypad -/+) are native here, the per-frame
 *     copy of the full view inside 4493cc and the drawers' hard-coded 640-byte
 *     row steps and 320/240 clip constants go through tools/subst_trilogy.txt
 *     (rt_hr_n = N during the game, 1 = original);
 *   - packet coordinates are 320x240 values: 4473d0 (the game's own "scale
 *     to the shrunk view" step, called by the quad handler 44a444) always
 *     scales by the view size, and the handlers that take raw coordinates
 *     (F3 4497dc, flat/gouraud 4498dc/449dd0 in their raw mode, TILE 44c904)
 *     get wrappers that scale the packet while they run;
 *   - 459010 (frame copy) first reduces the N x frame into the game's 1x
 *     buffer (so everything that reads it, and the VESA copy, still work) and
 *     hands the N x frame to the presenter (hires_frame16).
 * Texture coordinates are interpolated over the spans, so textures come out
 * at N x detail by themselves. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <string.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <SDL2/SDL.h>
#include "rt.h"

#define RET(n) (cpu.r[R_ESP] += 4 + (n))

u32 rt_hr_n = 1, rt_hr_k, rt_hr_rowtab;   /* (cpu.h) the frame's scale, 1 = original */
u32 rt_hr_w = 320, rt_hr_on;              /* (cpu.h) the frame's width at 1x (widescreen: wider), N x / wide pass on */
static u32 hr_off;                        /* widescreen: (width - 320) / 2, where the 320-wide picture (HUD, menus) sits */

#define HR_BUF0 0x30000000u                /* N x frames (15-bit), up to 6 x */
#define HR_BUF1 0x31000000u                /* (up to 576 x 240 at 6 x) */
#define BUF0    0x64c288u
#define BUF1    0x671a88u

extern int opt_scale;
extern void (*rt_wrap_orig(const char *native, u32 *addr))(void);

static int hr_ready;              /* a whole N x frame was drawn since the last mode change */
static int hr_drawn;              /* the frame being copied was drawn by the N x frame pass */
static u32 hr_shown_buf;          /* the N x buffer of the frame being presented */
static u32 hr_shown_n = 1, hr_shown_w = 320;

static u32 hr_frame_n = 1;        /* the scale of the last frame pass */
static void hr_leave(void);

static u32 cur_buf(void) { return RD8(0x4ad574) ? (rt_hr_on ? HR_BUF1 : BUF1) : (rt_hr_on ? HR_BUF0 : BUF0); }

static void probed(void (*f)(void), const char *what);
int gpu_on(void);
static int gpu_frame;   /* this frame is drawn by the GPU renderer (gpu_on and in play) */
int gpu_capture_poly(const double *x, const double *y, const double *u, const double *v, const double *z, int n);
static u32 prow_gen;
static int gpu_2d;    /* a screen overlay packet (HUD, menus) is being drawn: software */
/* HUD overlays stay software, except the ones that blend with the scene
   behind them (the motion tracker's see-through panel: mode 4 / 6) - those
   must be drawn over the GPU scene, in order */
static int gpu_2d_sw;   /* this overlay lies wholly on software pixels (the ammo digits on the HUD box): software */
static int gpu_2d_ok(void) { int m = RD8(0x8002d0); return !gpu_2d || (!gpu_2d_sw && (m == 4 || m == 6)); }
static u32 gpu_tex;   /* the rasterizer call's texture (eax: 44b934 / 44abb4 set 800160 from it) */
static int cmp_log;            /* AT_HRCMP pass: log every primitive (hrcmp.txt) */
static const char *tri_path;
static FILE *cmp_f;

/* ---- widescreen: a wider view, not a stretched one ----
   The game projects a vertex to x = X*H/Z + OFX (448490: OFX = word 4ad614,
   set by 44e4d4).  With [game] WideView=1 the frame is W x 240 (W from the
   window's shape, 428 at 16:9) and OFX moves right by (W - 320) / 2, so the
   same 3D view gets wider on both sides.  The 2D picture (HUD, menus, text:
   the packets in raw 320x240 coordinates) stays 320 wide, in the middle. */
extern int settings_int(const char *sec, const char *key, int def, int lo, int hi);
static u32 wide_width(void)
{
    const char *e = getenv(ENV("WIDE"));       /* AT_WIDE=<width>: tests (no window) */
    if (e) { u32 w = (u32)atoi(e) & ~1u; return w < 320 ? 320 : w > 576 ? 576 : w; }
    if (!settings_int("game", "WideView", 1, 0, 1)) return 320;
    extern double video_client_aspect(void);
    double a = video_client_aspect();
    if (a < 4.0 / 3.0 + 0.01) return 320;
    u32 w = (u32)(240.0 * a + 0.5) & ~1u;
    return w < 320 ? 320 : w > 576 ? 576 : w;
}

static s32 game_ofx = -1;                  /* the centre the game asked for */
static u32 geom_off;                       /* what is added to it now */
static void geom_apply(u32 off)
{
    if (game_ofx < 0) game_ofx = (s16)RD16(0x4ad614) - (s32)geom_off;
    geom_off = off;
    WR16(0x4ad614, (u16)(game_ofx + (s32)off));
    rt_game_var[2] = off ? 320 + 2 * off : 0;   /* the builders' right-edge culls (tools/subst_trilogy.txt) */
    {   /* the map cells' angle windows (427440) grow by the extra half-angle of the view */
        double h = (s32)RD32(0x800168) > 0 ? (double)(s32)RD32(0x800168) : 256.0;
        double d = off ? (atan2(160.0 + off, h) - atan2(160.0, h)) * 4096.0 / (2 * 3.14159265358979) + 8 : 0;
        rt_game_var[3] = (u32)d;
    }
}

/* 44e4d4 (wrap): set the projection centre (ax = x, dx = y) */
void N_geom_offset(void)
{
    s32 x = (s16)cpu.r[R_EAX];
    rt_wrap_orig("N_geom_offset", NULL)();
    if (x != 160) {
        /* another centre: the motion tracker (43a008 projects its blips around
           108h,0C0h, then sets A0h,78h back) - in the wide view its panel is at
           the right edge, so its centre goes there too */
        WR16(0x4ad614, (u16)(x + 2 * (s32)geom_off));
        return;
    }
    game_ofx = x;
    u32 keep = geom_off;
    geom_off = 0;
    geom_apply(keep);                     /* (the frame pass picks the width) */
}

static u32 hr_frame_w = 320;

/* The projectors (448128, 448490, 448924 ...) divide by each corner's depth;
   a polygon with a corner behind the camera (but not all of them) gets that
   corner thrown across the screen and the triangle rejects drop it.  At 4:3
   such walls are off screen; the wide view sees them at its sides (holes at
   the edges).  With widescreen on, a corner nearer than the game's near
   distance (20h) is projected as if on it (tools/subst_trilogy.txt). */
#define NEARZ 0x20
#define NEARZ_SLOT 0x32300000u
u32 rt_nearz(u32 a)
{
    s32 z = (s32)RD32(a);
    if (!rt_game_var[2] || z >= NEARZ || getenv(ENV("NONEAR"))) return a;
    WR32(NEARZ_SLOT, NEARZ);
    return NEARZ_SLOT;
}

/* ---- widescreen HUD: panels to the screen edges ----
   In play (the gun was drawn since the last frame and the Options panel is
   closed) each 2D element moves by its own place in the 320-wide picture:
   left-side ones stay at the left edge, right-side ones go to the right edge,
   the rest stay in the middle.  Small glyphs (text, panel digits) are joined
   into rows first (a scan of the ordering table), so a line moves as one.
   Menus and other screens stay in the middle as a whole. */
static int hud_on, gun_drawn;
typedef struct { s32 y, x0, x1; } Row;
static Row rows[96];
static int nrows;

/* the element's box in 320x240 units (0 = not a 2D packet) */
static int pk_box(u32 pk, s32 *x0, s32 *y0, s32 *x1, s32 *y1)
{
    static const u8 quad[] = {0x0c, 0x14, 0x1c, 0x24}, g3[] = {0x0c, 0x10, 0x14, 0x18};
    const u8 *v = NULL;
    int nv = 0;
    switch (RD32(pk + 4)) {
    case 0x44a444: case 0x44b234: case 0x44b400:   /* textured quads: 2D when +22 is set */
        if (!RD16(pk + 0x22)) return 0; v = quad; nv = 4; break;
    case 0x44b5cc: case 0x44b710: case 0x44b818: v = quad; nv = 3; break;
    case 0x4498dc: case 0x449dd0: if (!RD8(pk + 0x0b)) return 0; v = g3; nv = 4; break;
    case 0x4497dc: v = g3; nv = 3; break;
    case 0x44960c: *x0 = (s16)RD16(pk + 0x0c); *y0 = (s16)RD16(pk + 0x0e); *x1 = (s16)RD16(pk + 0x14); *y1 = (s16)RD16(pk + 0x16); break;
    case 0x44cc90: *x0 = (s16)RD16(pk + 0x0c); *y0 = (s16)RD16(pk + 0x0e); *x1 = *x0 + (s16)RD16(pk + 0x14); *y1 = *y0 + (s16)RD16(pk + 0x16); break;
    case 0x44e53c: *x0 = (s16)RD16(pk + 0x0c); *y0 = (s16)RD16(pk + 0x0e); *x1 = (s16)RD16(pk + 0x14); *y1 = (s16)RD16(pk + 0x1e); break;
    case 0x44c904: *x0 = (s16)RD16(pk + 0x0c); *y0 = (s16)RD16(pk + 0x0e); *x1 = *x0 + (s16)RD16(pk + 0x10); *y1 = *y0 + (s16)RD16(pk + 0x12); break;
    default: return 0;
    }
    if (v) {
        *x0 = *y0 = 1 << 30; *x1 = *y1 = -(1 << 30);
        for (int i = 0; i < nv; i++) {
            s32 x = (s16)RD16(pk + v[i]), y = (s16)RD16(pk + v[i] + 2);
            if (x < *x0) *x0 = x; if (x > *x1) *x1 = x;
            if (y < *y0) *y0 = y; if (y > *y1) *y1 = y;
        }
    }
    if (*x1 < *x0) { s32 t = *x0; *x0 = *x1; *x1 = t; }
    if (*y1 < *y0) { s32 t = *y0; *y0 = *y1; *y1 = t; }
    return 1;
}

static int is_glyph(s32 x0, s32 y0, s32 x1, s32 y1) { return x1 - x0 < 16 && y1 - y0 < 16; }

static void hud_scan(u32 ot)
{
    nrows = 0;
    int k = 0;
    for (u32 pk = ot; pk && k < 6000; pk = RD32(pk), k++) {
        s32 x0, y0, x1, y1;
        if (!pk_box(pk, &x0, &y0, &x1, &y1) || !is_glyph(x0, y0, x1, y1)) continue;
        int r;
        for (r = 0; r < nrows; r++)
            if (abs(rows[r].y - y0) <= 2 && x0 <= rows[r].x1 + 16 && x1 >= rows[r].x0 - 16) break;
        if (r == nrows) { if (nrows == 96) continue; rows[nrows].y = y0; rows[nrows].x0 = x0; rows[nrows].x1 = x1; nrows++; }
        else { if (x0 < rows[r].x0) rows[r].x0 = x0; if (x1 > rows[r].x1) rows[r].x1 = x1; }
    }
    for (int again = 1; again; ) {   /* rows that grew into each other */
        again = 0;
        for (int a = 0; a < nrows; a++)
            for (int b = a + 1; b < nrows; b++)
                if (abs(rows[a].y - rows[b].y) <= 2 && rows[b].x0 <= rows[a].x1 + 16 && rows[b].x1 >= rows[a].x0 - 16) {
                    if (rows[b].x0 < rows[a].x0) rows[a].x0 = rows[b].x0;
                    if (rows[b].x1 > rows[a].x1) rows[a].x1 = rows[b].x1;
                    rows[b] = rows[--nrows];
                    again = 1;
                }
    }
}

/* how far right an element with this box goes in the wide frame (1x pixels) */
static s32 hud_shift(s32 x0, s32 y0, s32 x1, s32 y1)
{
    s32 off = (s32)hr_off;
    if (!off || !hud_on) return off;
    if (is_glyph(x0, y0, x1, y1))
        for (int r = 0; r < nrows; r++)
            if (abs(rows[r].y - y0) <= 2 && x0 <= rows[r].x1 + 16 && x1 >= rows[r].x0 - 16) { x0 = rows[r].x0; x1 = rows[r].x1; break; }
    if (x0 < 40) return 0;
    if (x1 > 280) return 2 * off;
    if (x1 <= 168) return 0;
    if (x0 >= 152) return 2 * off;
    return off;
}
static s32 hud_shift_pk(u32 pk)
{
    s32 x0, y0, x1, y1;
    int ok = pk_box(pk, &x0, &y0, &x1, &y1);
    s32 s = ok ? hud_shift(x0, y0, x1, y1) : (s32)hr_off;
    {   /* AT_HUDLOG=ms: the decisions of one frame */
        static int at = -1;
        static u64 until;
        if (at < 0) { const char *e = getenv(ENV("HUDLOG")); at = e ? atoi(e) : 0; }
        u64 now = SDL_GetTicks64();
        if (at > 0 && now >= (u64)at) { until = now + 25; at = 0; }
        if (until && now < until)
            rt_log("hud %08x h %08x box %d,%d-%d,%d shift %d on %d\n", pk, RD32(pk + 4), ok ? x0 : -1, ok ? y0 : -1, ok ? x1 : -1, ok ? y1 : -1, s, hud_on);
    }
    return s;
}

/* 428c54 (wrap): the gun (the only user: 43e93c) - a quad in view space at
   fixed 320x240 places: to the middle of the wide view */
void N_gun_sprite(void)
{
    u32 pk = RD32(0x63e2e0);
    rt_wrap_orig("N_gun_sprite", NULL)();
    gun_drawn = 1;
    s32 off = rt_game_var[2] ? ((s32)rt_game_var[2] - 320) / 2 : 0;
    if (off) for (int i = 0; i < 4; i++) WR16(pk + 0x0c + 8 * i, (u16)((s16)RD16(pk + 0x0c + 8 * i) + off));
}

/* AT_SWEEP=ms[,x,z[,pitch[,step]]] (tests): from <ms> on the player stands at
   x,z (hex, 4b0a48 / 4b0a4c; default: where he is) and the view turns <step>
   (hex, default 10h of 1000h) per frame at view pitch <pitch> (hex, signed 16-bit,
   default 0); each frame is written to sweep/<pitch>_<yaw>.raw (the N x frame,
   rt_hr_w*N x 240*N, 15-bit) - two runs (wide / 4:3, near clamp on / off) give
   the same views to compare (tools/sweepcmp.py).  One turn, then the game ends. */
static int sweep_play, sweep_cur_yaw = -1;   /* (the yaw of the frame drawn next) */
static void sweep_frame(void)
{
    static int at = -1, k = -1, held;
    static s32 sx, sz, pitch, step;
    if (at < 0) {
        const char *e = getenv(ENV("SWEEP"));
        at = 0;
        if (e) {
            char *p;
            at = (int)strtol(e, &p, 10);
            sx = sz = -1; pitch = 0; step = 0x10;
            if (*p == ',') { sx = (s32)strtol(p + 1, &p, 16); if (*p == ',') sz = (s32)strtol(p + 1, &p, 16); }
            if (*p == ',') pitch = (s16)strtol(p + 1, &p, 16);
            if (*p == ',') step = (s32)strtol(p + 1, &p, 16);
        }
    }
    if (!at || SDL_GetTicks64() < (u64)at || !sweep_play) return;
    if (k < 0) {
        if (sx < 0) { sx = (u16)RD16(0x4b0a48); sz = (u16)RD16(0x4b0a4c); }
        rt_log("sweep: at %x,%x pitch %d step %x\n", sx, sz, pitch, step);
        if (getenv(ENV("OBJLIST"))) {   /* the level's objects (4423e8: 24h-byte records at [6483d8], count 6483de) */
            u32 base = RD32(0x6483d8), n = RD16(0x6483de);
            for (u32 i = 0; i < n && i < 400; i++) {
                u32 o = base + i * 0x24;
                rt_log("obj %u: x %x y %x z %x model %u type %02x\n", i, RD16(o), RD16(o + 2), RD16(o + 4), RD16(o + 0x1a), RD8(o + 0x10));
            }
        }
        CreateDirectoryA("sweep", NULL);
        k = 0; held = 0;
    } else if (++held == 3) {   /* each view is held 3 frames; the 3rd is surely drawn with it */
        {
            char fn[64];
            if (getenv(ENV("SWEEPPOS"))) snprintf(fn, sizeof fn, "sweep/%04x_%04x_%03x.raw", sx & 0xffff, sz & 0xffff, (k * step) & 0xfff);
            else snprintf(fn, sizeof fn, "sweep/%04x_%03x.raw", pitch & 0xffff, (k * step) & 0xfff);
            FILE *f = fopen(fn, "wb");
            if (rt_hr_on) {
                u32 src = RD8(0x4ad574) ? HR_BUF1 : HR_BUF0;
                if (f) fwrite(MEM + src, 2, rt_hr_w * rt_hr_n * 240 * rt_hr_n, f);
            } else if (f)   /* 1x, 4:3: the game's own frame (the one just drawn: 4ad574 toggled by the copy) */
                for (int y = 0; y < 240; y++) fwrite(MEM + (RD8(0x4ad574) ? BUF0 : BUF1) + (u32)y * 640, 2, 320, f);
            if (f) fclose(f);
            if (getenv(ENV("SWEEPOUT"))) {   /* AT_SWEEPOUT=1: also the final picture (GPU renderer) as .bmp */
                extern char video_shot_name[300];
                snprintf(video_shot_name, sizeof video_shot_name, "%.*s.bmp", (int)(strlen(fn) - 4), fn);
            }
        }
        k++; held = 0;
        if (k * step >= 0x1000 && getenv(ENV("SWEEPPOS"))) {
            /* AT_SWEEPPOS=x,z;x,z;... (hex): one turn at each position, then the next */
            static const char *pl;
            if (!pl) pl = getenv(ENV("SWEEPPOS"));
            else if ((pl = strchr(pl, ';')) != NULL) pl++;
            if (pl && *pl) { char *q; sx = (s32)strtol(pl, &q, 16); if (*q == ',') sz = (s32)strtol(q + 1, &q, 16); k = 0; }
        }
        if (k * step >= 0x1000) { rt_log("sweep: done, %d views %ux%u\n", k, rt_hr_w * rt_hr_n, 240 * rt_hr_n); exit(0); }
    }
    WR16(0x4b0a48, (u16)sx);
    WR16(0x4b0a4c, (u16)sz);
    WR16(0x4b0a52, (u16)((k * step) & 0xfff));   /* yaw */
    sweep_cur_yaw = held == 2 ? (k * step) & 0xfff : -1;   /* (the next frame drawn is the saved one) */
    WR16(0x4b0a50, (u16)pitch);
    WR16(0x4b0b42, (u16)pitch);
    WR16(0x4b0a64, 0);                           /* no speed */
}

/* 4493cc: draw the ordering table (the whole frame) - the scale is chosen here */
void N_hr_frame(void)
{
    { extern void gpu_refresh(void); gpu_refresh(); }
    {   /* AT_FRAMES=1: frame passes per second (the fps counter counts changed 1x pictures) */
        static int on = -1, n; static u64 t0;
        if (on < 0) on = getenv(ENV("FRAMES")) != NULL;
        if (on) { u64 t = SDL_GetTicks64(); n++; if (!t0) t0 = t; if (t - t0 >= 2000) { rt_log("frames: %.1f per second\n", n * 1000.0 / (t - t0)); n = 0; t0 = t; } }
    }
    u32 frame_site = RD32(cpu.r[R_ESP]);   /* which of the game's 4 frame calls (save states) */
    {   /* AT_LEVEL=<index> (tests): the first level loads that level's map and
           graphics instead (table 4a4fa0: per level GFX path, MAP path at +0c,
           18h apart; 0 = L111, 1 = L112 ...) */
        static int done;
        const char *e = getenv(ENV("LEVEL"));
        if (e && !done) {
            done = 1;
            u32 i = (u32)atoi(e), a = 0x4a4fa0 + i * 0x18;
            WR32(0x4a4fa0, RD32(a));
            WR32(0x4a4fac, RD32(a + 0xc));
            rt_log("test: level 1 -> %s\n", (const char *)(MEM + RD32(a + 0xc)));
        }
    }
    u32 n = (u32)opt_scale;
    { const char *e = getenv(ENV("HRSCALE")); if (e) n = (u32)atoi(e); }
    if (n < 1) n = 1;
    if (n > 6) n = 6;
    /* wide only in play (the gun drawn lately, the Options panel closed): menus,
       the panel and the briefings keep their 4:3 picture.  This frame's
       vertices were made for the current shift (geom_off): it is drawn at that
       width, the next one gets the wanted width. */
    static int since_gun = 1000;
    since_gun = gun_drawn ? 0 : since_gun + 1;
    int play = since_gun < 3;   /* (no gun behind the Options panel, menus, briefings) */
    sweep_play = play;
    {   /* AT_OBJPOOL=ms: once in play, the level's object pool ([647c2c], 28h each: +0 x, +2 y, +4 z,
           +14 cell, +18 kind, +19 flags (bit 0: destroyed / no damage), +1a health, +1c contents) */
        static int at = -1;
        if (at < 0) { const char *e = getenv(ENV("OBJPOOL")); at = e ? atoi(e) : 0; }
        if (at > 0 && play && SDL_GetTicks64() >= (u64)at) {
            at = 0;
            {   /* the map cells too: objpool_cells.bin (cell grid [4b0c68], width [4b0c58] / height [4b0c5a],
                   16 bytes each; x / z offsets [4b0c5c] / [4b0c5e]) */
                u32 cb = RD32(0x4b0c68), cw = RD16(0x4b0c58), ch = RD16(0x4b0c5a);
                rt_log("cells %08x %u x %u off %d %d\n", cb, cw, ch, (s16)RD16(0x4b0c5c), (s16)RD16(0x4b0c5e));
                FILE *cf = cb && cw * ch < 65536 ? fopen("objpool_cells.bin", "wb") : NULL;
                if (cf) { fwrite(MEM + cb, 16, (size_t)cw * ch, cf); fclose(cf); }
            }
            {   /* hidden items (what objects / enemies release): [648174], 8 bytes each, count [648180] */
                u32 hb = RD32(0x648174), hn = RD16(0x648180);
                rt_log("hidden %08x count %u\n", hb, hn);
                for (u32 i = 0; hb && i < hn && i < 256; i++)
                    rt_log("hid %3u: %02x %02x %02x %02x %02x %02x %02x %02x\n", i, RD8(hb + i * 8), RD8(hb + i * 8 + 1), RD8(hb + i * 8 + 2), RD8(hb + i * 8 + 3),
                           RD8(hb + i * 8 + 4), RD8(hb + i * 8 + 5), RD8(hb + i * 8 + 6), RD8(hb + i * 8 + 7));
            }
            {   /* level logic: [64834c], 4 bytes each (op, next, args), count [648350]; op 2 = release a hidden item */
                u32 cb2 = RD32(0x64834c), cn = RD16(0x648350);
                rt_log("logic %08x count %u\n", cb2, cn);
                for (u32 i = 0; cb2 && i < cn && i < 512; i++)
                    rt_log("cmd %3u: op %u next %3u args %02x %02x\n", i, RD8(cb2 + i * 4), RD8(cb2 + i * 4 + 1), RD8(cb2 + i * 4 + 2), RD8(cb2 + i * 4 + 3));
            }
            for (u32 e = RD32(0x647a10), k = 0; e && k < 300; e = RD32(e + 0xc8), k++)   /* enemies: list [647a10], next +c8 */
                rt_log("nme %3u %08x: x %6d y %6d z %6d box %d %d %d st %02x 6c %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x type %08x\n", k, e, (s16)RD16(e), (s16)RD16(e + 2), (s16)RD16(e + 4),
                       (s16)RD16(e + 8), (s16)RD16(e + 0xa), (s16)RD16(e + 0xc), RD8(e + 0x6f), RD8(e + 0x6c), RD8(e + 0x6d), RD8(e + 0x6e), RD8(e + 0x70), RD8(e + 0x71), RD8(e + 0x72),
                       RD8(e + 0x73), RD8(e + 0x74), RD8(e + 0x75), RD8(e + 0x76), RD32(e + 0x78));
            u32 base = RD32(0x647c2c);
            for (u32 i = 0; i < 256 && base; i++) {
                u32 p = base + i * 0x28;
                u8 kind = RD8(p + 0x18);
                if (kind < 0x14 || kind > 0x25) continue;
                rt_log("obj %3u: kind %2u flags %02x health %5d x %6d y %6d z %6d c %02x %02x +20 %02x %02x %04x %04x %04x\n", i, kind, RD8(p + 0x19), (s16)RD16(p + 0x1a),
                       (s16)RD16(p), (s16)RD16(p + 2), (s16)RD16(p + 4), RD8(p + 0x1c), RD8(p + 0x1d), RD8(p + 0x20), RD8(p + 0x21), RD16(p + 0x22), RD16(p + 0x24), RD16(p + 0x26));
            }
        }
    }
    {   /* AT_TELEPORT=ms,x,z,yaw (hex x, z, yaw; tests): once in play, put the player there.
           AT_NMEWATCH=i: log enemy i of the list ([647a10]) every 250 ms (position, state bytes) */
        static int at = -1, wi = -2; static s32 tx, tz, tyaw; static u64 next;
        if (at < 0) { const char *e = getenv(ENV("TELEPORT")); at = 0; if (e) { char *p; at = (int)strtol(e, &p, 10); tx = tz = tyaw = 0; if (*p == ',') tx = (s32)strtol(p + 1, &p, 16); if (*p == ',') tz = (s32)strtol(p + 1, &p, 16); if (*p == ',') tyaw = (s32)strtol(p + 1, &p, 16); } }
        if (at > 0 && play && SDL_GetTicks64() >= (u64)at) { at = 0; WR16(0x4b0a48, (u16)tx); WR16(0x4b0a4c, (u16)tz); WR16(0x4b0a52, (u16)tyaw); rt_log("teleport %x %x yaw %x\n", tx, tz, tyaw); }
        {   /* AT_POKEOR=ms,addr,mask (hex addr / mask): once in play, OR a byte (e.g. 4b0ab4 80 = the Auto mapper) */
            static int pat = -1; static u32 pa, pm;
            if (pat < 0) { const char *e = getenv(ENV("POKEOR")); pat = 0; if (e) { char *p; pat = (int)strtol(e, &p, 10); if (*p == ',') pa = (u32)strtoul(p + 1, &p, 16); if (*p == ',') pm = (u32)strtoul(p + 1, &p, 16); } }
            if (pat > 0 && play && SDL_GetTicks64() >= (u64)pat) { pat = 0; WR8(pa, RD8(pa) | (u8)pm); rt_log("poke %x |= %x\n", pa, pm); }
        }
        if (wi == -2) { const char *e = getenv(ENV("NMEWATCH")); wi = e ? atoi(e) : -1; }
        if (wi >= 0 && play && SDL_GetTicks64() >= next) {
            next = SDL_GetTicks64() + 250;
            u32 e = RD32(0x647a10);
            for (int k = 0; e && k < wi; k++) e = RD32(e + 0xc8);
            if (e) rt_log("watch %llu: x %d y %d z %d 6f %02x 73 %02x 6c %02x 6d %02x 6e %02x 70 %02x 72 %02x 76 %02x 4e %04x 50 %04x 58 %04x\n", (unsigned long long)SDL_GetTicks64(), (s16)RD16(e), (s16)RD16(e + 2), (s16)RD16(e + 4),
                          RD8(e + 0x6f), RD8(e + 0x73), RD8(e + 0x6c), RD8(e + 0x6d), RD8(e + 0x6e), RD8(e + 0x70), RD8(e + 0x72), RD8(e + 0x76), RD16(e + 0x4e), RD16(e + 0x50), RD16(e + 0x58));
        }
    }
    {   /* AT_POSLOG=ms: the player's x, z (4b0a48 / 4b0a4c) and yaw (4b0a52) every ms in play */
        static int ms = -1; static u64 next;
        if (ms < 0) { const char *e = getenv(ENV("POSLOG")); ms = e ? atoi(e) : 0; }
        if (ms > 0 && play && SDL_GetTicks64() >= next) {
            next = SDL_GetTicks64() + (u64)ms;
            rt_log("pos %llu: x %04x z %04x yaw %03x\n", (unsigned long long)SDL_GetTicks64(), RD16(0x4b0a48), RD16(0x4b0a4c), RD16(0x4b0a52) & 0xfff);
        }
    }
    u32 want = play ? wide_width() : 320;
    u32 w = 320 + 2 * geom_off;
    if (n != hr_frame_n || w != hr_frame_w) { hr_frame_n = n; hr_frame_w = w; hr_ready = 0; }
    rt_hr_n = n;                             /* N x / wide for this frame pass only (hr_leave) */
    rt_hr_w = w;
    /* the GPU renderer: in play only (menus, briefings and the Options panel
       keep the game's own 1x picture - its 2D text is not captured) */
    gpu_frame = gpu_on() && play;
    if (!gpu_frame) { extern void gpu3d_frame_abort(void); gpu3d_frame_abort(); }
    rt_hr_on = n > 1 || w != 320 || gpu_frame;   /* (the GPU renderer: always the frame pass) */
    hr_off = (w - 320) / 2;
    hud_on = hr_off && play;              /* in play: HUD to the edges */
    gun_drawn = 0;
    if (hud_on) hud_scan(cpu.r[R_EAX]);
    if (geom_off != (want - 320) / 2) geom_apply((want - 320) / 2);   /* the next frame's vertices */
    WR32(0x800198, 2 * rt_hr_w * rt_hr_n);  /* row pitch (set once by the game, at 1x) */
    /* the whole N x frame starts black, as the game's own clear (45e769) does at 1x */
    if (rt_hr_on && gpu_frame) {   /* GPU renderer: the software picture starts empty (8000h: the GPU scene shows) */
        extern void gpu3d_frame_begin(float fw, float fh);
        u16 *p = (u16 *)(MEM + (RD8(0x4ad574) ? HR_BUF1 : HR_BUF0));
        for (u32 i = 0, e = rt_hr_w * rt_hr_n * 240 * rt_hr_n; i < e; i++) p[i] = 0x8000;
        gpu3d_frame_begin((float)(rt_hr_w * rt_hr_n), (float)(240 * rt_hr_n));
        prow_gen++;
    } else if (rt_hr_on) memset(MEM + (RD8(0x4ad574) ? HR_BUF1 : HR_BUF0), 0, 2 * rt_hr_w * rt_hr_n * 240 * rt_hr_n);
    {   /* AT_OTLOG=ms: log the ordering table of one frame (handler + packet words) */
        static int at = -1;
        if (at < 0) { const char *e = getenv(ENV("OTLOG")); at = e ? atoi(e) : 0; }
        if (at > 0 && SDL_GetTicks64() >= (u64)at) {
            at = 0;
            int k = 0;
            for (u32 pk = cpu.r[R_EAX]; pk && k < 3000; pk = RD32(pk), k++)
                rt_log("ot %08x h %08x: %08x %08x %08x %08x %08x %08x %08x\n", pk, RD32(pk + 4), RD32(pk + 8), RD32(pk + 12),
                       RD32(pk + 16), RD32(pk + 20), RD32(pk + 24), RD32(pk + 28), RD32(pk + 32));
        }
    }
    {   /* AT_HRCMPALL=k (tests): every k-th frame in play the same ordering
           table twice - at N x and at 1x (wide too) - and the frames where the
           N x picture differs from the 1x one beyond edge noise are written to
           cmp/<n>_hr.raw (N x) and cmp/<n>_lo.raw (1x): holes / wrong pieces of
           the N x path show up without having to stand at the spot */
        static int every = -1, cnt, saved;
        if (every < 0) { const char *e = getenv(ENV("HRCMPALL")); every = e ? atoi(e) : 0; }
        if (every > 0 && rt_hr_n > 1 && play && ++cnt % every == 0 && saved < 60) {
            u32 regs[8], nn = rt_hr_n, W = rt_hr_w, a574 = RD8(0x4ad574), ra;
            memcpy(regs, cpu.r, sizeof regs);
            void (*f)(void) = rt_wrap_orig("N_hr_frame", &ra);
            u32 buf = a574 ? HR_BUF1 : HR_BUF0;
            hr_drawn = 1;
            cpu.r[R_ESP] -= 4; WR32(cpu.r[R_ESP], ra);
            f();                                            /* N x pass */
            static u16 *hi; static size_t hin;
            size_t hn = (size_t)W * nn * 240 * nn;
            if (hin < hn) { free(hi); hi = malloc(hn * 2); hin = hn; }
            memcpy(hi, MEM + buf, hn * 2);
            /* the same table at 1x (the wide frame at n = 1) */
            memcpy(cpu.r, regs, sizeof regs);
            WR8(0x4ad574, a574);
            rt_hr_n = 1; rt_hr_w = W; rt_hr_on = 1;
            WR32(0x800198, 2 * W); WR32(0x4ad548, W - 1); WR32(0x4ad54c, 239); WR32(0x800294, W); WR32(0x80029c, 240); WR32(0x4ad58c, buf);
            memset(MEM + buf, 0, (size_t)W * 240 * 2);
            cpu.r[R_ESP] -= 4; WR32(cpu.r[R_ESP], ra);
            f();                                            /* 1x pass */
            hr_drawn = 0;
            const u16 *lo = (const u16 *)(MEM + buf);
            int bad = 0;
            for (u32 y = 60; y < 200; y++)   /* (the 3D view without the HUD panels) */
                for (u32 x = 0; x < W - 110; x++) {
                    u16 p = hi[(y * nn + nn / 2) * W * nn + x * nn + nn / 2], q = lo[y * W + x];
                    int dr = abs((int)((p >> 10) & 31) - (int)((q >> 10) & 31)), dg = abs((int)((p >> 5) & 31) - (int)((q >> 5) & 31)), db = abs((int)(p & 31) - (int)(q & 31));
                    if (dr > 10 || dg > 10 || db > 10) bad++;
                }
            if (bad > 120) {
                char fn[64];
                CreateDirectoryA("cmp", NULL);
                snprintf(fn, sizeof fn, "cmp/%04d_hr.raw", saved);
                FILE *fo = fopen(fn, "wb"); if (fo) { fwrite(hi, 2, hn, fo); fclose(fo); }
                snprintf(fn, sizeof fn, "cmp/%04d_lo.raw", saved);
                fo = fopen(fn, "wb"); if (fo) { fwrite(lo, 2, (size_t)W * 240, fo); fclose(fo); }
                rt_log("hrcmpall: frame %d: %d pixels differ -> cmp/%04d (%ux, w %u) at %x,%x yaw %x pitch %x\n", cnt, bad, saved, nn, W,
                       RD16(0x4b0a48), RD16(0x4b0a4c), RD16(0x4b0a52), RD16(0x4b0a50));
                saved++;
            }
            rt_hr_n = nn; rt_hr_w = W; rt_hr_on = 1;
            hr_leave();
            hr_ready = 0;
            { extern void nearclip_new_frame(void); nearclip_new_frame(); }
            RET(0);
            return;
        }
    }
    {   /* AT_HRCMP=ms: draw that frame's ordering table at N x (hr.raw) and
           again at 1x (lo1.raw) - the same packets, for comparing */
        static int at = -1;
        if (at < 0) { const char *e = getenv(ENV("HRCMP")); at = e ? atoi(e) : 0; }
        if (at > 0 && rt_hr_n > 1 && rt_hr_w == 320 && SDL_GetTicks64() >= (u64)at) {
            at = 0;
            u32 regs[8], nn = rt_hr_n, a574 = RD8(0x4ad574), ra;
            memcpy(regs, cpu.r, sizeof regs);
            void (*f)(void) = rt_wrap_orig("N_hr_frame", &ra);
            cmp_f = fopen("hrcmp_hr.txt", "w"); cmp_log = 1;
            cpu.r[R_ESP] -= 4; WR32(cpu.r[R_ESP], ra);
            f();                                            /* N x pass (copies, toggles 4ad574) */
            fclose(cmp_f); cmp_f = fopen("hrcmp_lo.txt", "w");
            FILE *fo = fopen("hr.raw", "wb");
            if (fo) { fwrite(MEM + (a574 ? HR_BUF1 : HR_BUF0), 2, 320 * nn * 240 * nn, fo); fclose(fo); }
            memcpy(cpu.r, regs, sizeof regs);
            WR8(0x4ad574, a574);
            rt_hr_n = 1;
            rt_hr_on = 0;
            WR32(0x800198, 0x280);
            cpu.r[R_ESP] -= 4; WR32(cpu.r[R_ESP], ra);
            f();                                            /* 1x pass of the same table */
            fclose(cmp_f); cmp_f = NULL; cmp_log = 0;
            fo = fopen("lo1.raw", "wb");
            if (fo) { fwrite(MEM + (a574 ? BUF1 : BUF0), 2, 320 * 240, fo); fclose(fo); }
            rt_hr_n = nn;
            rt_hr_on = 1;
            WR32(0x800198, 0x280u * nn);
            hr_ready = 0;
            rt_log("hrcmp: %ux frame written\n", nn);
            RET(0);
            return;
        }
    }
    hr_drawn = rt_hr_on;
    rt_wrap_orig("N_hr_frame", NULL)();
    hr_drawn = 0;
    sweep_frame();
    { extern void nearclip_new_frame(void); nearclip_new_frame(); }
    { extern void face_log_frame(void); face_log_frame(); }
    if (sweep_play) { extern void state_frame(u32 site); state_frame(frame_site); }   /* save states: in play only (src/rt/state.c) */
    hr_leave();
}

/* N x only inside the frame pass: everything the game draws elsewhere (fades,
   screens around the movies and level loads) goes to its 1x buffers with the
   1x pitch and view - with the N x pitch left in place such a draw ran past
   the 1x buffer into the shade table behind it (6972c8: blue dark colours
   for the rest of the session) */
static void hr_leave(void)
{
    if (!rt_hr_on) return;
    u32 n = rt_hr_n, k = RD8(0x4ad550);
    rt_hr_n = 1;
    rt_hr_w = 320;
    rt_hr_on = 0;
    WR32(0x800198, 0x280);
    if (k > 4) k = 4;
    u32 shrunk = RD8(0x8002d3) != 0, w = shrunk ? 320 - 40 * k : 320, h = shrunk ? 240 - 30 * k : 240;
    WR32(0x4ad54c, h - 1);
    WR32(0x4ad548, w - 1);
    WR32(0x800294, w);
    WR32(0x80029c, h);
    WR32(0x4ad58c, cur_buf() + (shrunk ? 15 * k * 640 + 20 * k * 2 : 0));
    hr_frame_n = n;
}

/* 447324: full view */
void N_vp_full(void)
{
    u32 n = rt_hr_n;
    WR8(0x8002d3, 0);
    WR32(0x4ad54c, 240 * n - 1);
    WR32(0x4ad548, rt_hr_w * n - 1);
    WR32(0x800294, rt_hr_w * n);
    WR32(0x80029c, 240 * n);
    WR32(0x4ad58c, cur_buf());
    RET(0);
}

/* 447044: the view shrunk with keypad -/+: level k (4ad550, 0-4) leaves a
   border of 20k x 15k pixels (320x240 space) */
void N_vp_shrink(void)
{
    u32 n = rt_hr_n, k = RD8(0x4ad550);
    if (k > 4) k = 4;
    u32 w = (rt_hr_w - 40 * k) * n, h = (240 - 30 * k) * n;
    WR8(0x8002d3, 1);
    WR32(0x4ad54c, h - 1);
    WR32(0x4ad548, w - 1);
    WR32(0x800294, w);
    WR32(0x80029c, h);
    WR32(0x4ad58c, cur_buf() + 15 * k * n * RD32(0x800198) + 20 * k * n * 2);
    RET(0);
}

/* 4473d0: packet coordinates (320x240 space, in 800210-21c / 800220-22c) to
   the view: the game does it only for a shrunk view; at N x always */
/* x coordinates beyond +-32767 N x pixels overflow when the quad routine
   turns them into 16.16 (vertices far off screen, near the camera): the
   exact values are kept here by their overflowed 16.16 form, and the
   triangle wrapper takes them back and clips the triangle itself */
static struct { u32 key; s32 x; } bigx[16];
static int nbigx;
static int big_x(u32 fx, double *x)
{
    for (int i = 0; i < nbigx; i++) if (bigx[i].key == fx) { *x = bigx[i].x; return 1; }
    return 0;
}

void N_vp_scale(void)
{
    extern void nearclip_vp_before(void), nearclip_vp_after(void);
    nearclip_vp_before();
    if (RD16(0x4ad550) != 0 || rt_hr_on) {
        s32 w = (s32)RD32(0x800294), h = (s32)RD32(0x80029c);
        nbigx = 0;
        for (int i = 0; i < 4; i++) {
            s32 x = (s32)RD32(0x800210 + i * 4) * w / (s32)rt_hr_w;   /* (wide: the game's x is in W x 240 space) */
            WR32(0x800210 + i * 4, (u32)x);
            WR32(0x800220 + i * 4, (u32)((s32)RD32(0x800220 + i * 4) * h / 0xf0));
            if ((x > 32767 || x < -32768) && nbigx < 16) { bigx[nbigx].key = (u32)x << 16; bigx[nbigx].x = x; nbigx++; }
        }
    }
    nearclip_vp_after();
    RET(0);
}

/* scale n packet shorts at the given offsets (x, y pairs) while the handler
   runs; widescreen: the x of these 320x240 packets moves to the middle */
static void scaled_call(const char *name, const u8 *offs, int cnt)
{
    u32 pk = cpu.r[R_EAX];
    u16 save[8];
    int on = rt_hr_on;
    s32 sh = on ? hud_shift_pk(pk) : 0;
    if (on) for (int i = 0; i < cnt; i++) {
        save[i] = (u16)RD16(pk + offs[i]);
        WR16(pk + offs[i], (u16)(((s16)save[i] + (i & 1 ? 0 : sh)) * (s32)rt_hr_n));
    }
    rt_wrap_orig(name, NULL)();
    if (on) for (int i = 0; i < cnt; i++) WR16(pk + offs[i], save[i]);
}

/* 4497dc: POLY_F3, raw coordinates x/y at +0c..+16 */
static void N_pk_f3_impl(void)
{
    static const u8 o[] = {0x0c, 0x0e, 0x10, 0x12, 0x14, 0x16};
    scaled_call("N_pk_f3", o, 6);
}

/* 4498dc / 449dd0: three-point packets; byte +0b = 0: coordinates in 320x240
   space scaled to the view by the handler itself, else raw screen pixels */
static const u8 o_g3[] = {0x0c, 0x0e, 0x10, 0x12, 0x14, 0x16, 0x18, 0x1a};
/* the raw-pixel ones are HUD bars (gradient quads): at N x the rasterizer ran
   their flat bottom row across the whole screen (the green line under the
   HUD) - drawn at 1x, blocks into the N x frame, as the other bars */
static void lowres_call(const char *name, s32 x, s32 y, s32 w, s32 h);
static void raw_g3(const char *name)
{
    s32 x0, y0, x1, y1;
    if (!rt_hr_on || !pk_box(cpu.r[R_EAX], &x0, &y0, &x1, &y1)) { scaled_call(name, o_g3, 8); return; }
    lowres_call(name, x0, y0, x1 - x0 + 1, y1 - y0 + 1);
}
static void N_pk_4498dc_impl(void)
{
    if (getenv(ENV("PKLOG")) && cpu.r[R_EAX] == 0x4b2668) {
        static int k;
        u32 pk = cpu.r[R_EAX];
        if (k++ < 3) rt_log("pk %08x: %08x %08x %08x %08x %08x %08x 294 %u 29c %u 548 %u 54c %u 58c %08x\n", pk, RD32(pk + 8), RD32(pk + 12), RD32(pk + 16),
                            RD32(pk + 20), RD32(pk + 24), RD32(pk + 28), RD32(0x800294), RD32(0x80029c), RD32(0x4ad548), RD32(0x4ad54c), RD32(0x4ad58c));
    }
    extern int nc_obj;
    nc_obj++;   /* the game's own near handling (nearclip.c) */
    if (RD8(cpu.r[R_EAX] + 0x0b)) raw_g3("N_pk_4498dc");
    else rt_wrap_orig("N_pk_4498dc", NULL)();
    nc_obj--;
}
static void N_pk_449dd0_impl(void)
{
    if (getenv(ENV("G3LOG")) && sweep_cur_yaw >= 0) {   /* AT_G3LOG: the 3-point packets of the AT_PROBEYAW frame */
        const char *py2 = getenv(ENV("PROBEYAW"));
        u32 pk = cpu.r[R_EAX];
        if (!py2 || (int)strtol(py2, NULL, 16) == sweep_cur_yaw)
            rt_log("g3 %08x c %08x: %d,%d %d,%d %d,%d %d,%d\n", pk, RD32(pk + 8), (s16)RD16(pk + 0xc), (s16)RD16(pk + 0xe), (s16)RD16(pk + 0x10), (s16)RD16(pk + 0x12),
                   (s16)RD16(pk + 0x14), (s16)RD16(pk + 0x16), (s16)RD16(pk + 0x18), (s16)RD16(pk + 0x1a));
    }
    extern int nc_obj;
    nc_obj++;   /* the game's own near handling (nearclip.c): the cryo pods' dark glass lids */
    if (RD8(cpu.r[R_EAX] + 0x0b)) raw_g3("N_pk_449dd0");
    else rt_wrap_orig("N_pk_449dd0", NULL)();
    nc_obj--;
}

/* 44c904: TILE (solid rectangle x,y,w,h at +0c, colour word at +08) on the
   whole screen */
static void N_pk_tile_impl(void)
{
    if (!rt_hr_on) { rt_wrap_orig("N_pk_tile", NULL)(); return; }
    u32 pk = cpu.r[R_EAX], n = rt_hr_n, W = rt_hr_w;
    s32 x = (s16)RD16(pk + 0x0c), y = (s16)RD16(pk + 0x0e), w = (s16)RD16(pk + 0x10), h = (s16)RD16(pk + 0x12);
    u16 c = (u16)RD16(pk + 8);
    if (x + w <= 0 || x >= (s32)W || y + h <= 0 || y >= 240) { RET(0); return; }
    if (x <= 0 && x + w >= 320) { x = 0; w = (s32)W; }   /* across the whole screen: the whole wide frame */
    else if (getenv(ENV("TILELOG"))) { static int k; if (k++ < 400) rt_log("tile %d,%d %dx%d W %u c %04x\n", x, y, w, h, W, c); }
    /* else: a projected point (bullets, tracker blips - 44884c), already in the
       wide view's coordinates: no HUD shift */
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > (s32)W) w = (s32)W - x;
    if (y + h > 240) h = 240 - y;
    u32 base = RD8(0x4ad574) ? HR_BUF1 : HR_BUF0, pitch = 2 * W * n;
    for (u32 r = (u32)y * n; r < (u32)(y + h) * n; r++) {
        u16 *p = (u16 *)(MEM + base + r * pitch) + x * n;
        for (u32 i = 0; i < (u32)w * n; i++) p[i] = c;
    }
    RET(0);
}

/* 459010: copy the frame to the screen - first reduce the N x frame into the
   game's own 1x buffer (centre sample of each N x N block) */
void N_hr_copy(void)
{
    /* a copy outside the frame pass (fades, screens the game builds itself at
       1x): show the game's own picture */
    if (rt_hr_on && hr_drawn) {
        u32 n = rt_hr_n, src = RD32(0x4ad590) == BUF1 ? HR_BUF1 : HR_BUF0, dst = RD32(0x4ad590);
        u32 pitch = 2 * rt_hr_w * n, c = n / 2;
        for (u32 y = 0; y < 240; y++) {   /* (widescreen: the middle 320 columns) */
            const u16 *s = (const u16 *)(MEM + src + (y * n + c) * pitch) + hr_off * n + c;
            u16 *d = (u16 *)(MEM + dst + y * 640);
            for (u32 x = 0; x < 320; x++) d[x] = s[x * n];
        }
        hr_shown_buf = src;
        hr_shown_n = n;
        hr_shown_w = rt_hr_w;
        hr_ready = 1;
        { extern void gpu3d_frame_end(void); gpu3d_frame_end(); }   /* (GPU renderer: this frame's triangles are the shown ones) */
        {   /* AT_HRDUMP=ms[,ms...]: write the N x frame (raw 15-bit) and the 1x one
               to hr.raw / lo.raw (AT_HRDUMPFILE=<name>: <name>0.raw, <name>1.raw ...) */
            static int at = -1, k;
            static const char *list;
            if (at < 0) { list = getenv(ENV("HRDUMP")); at = list ? atoi(list) : 0; }
            if (at > 0 && SDL_GetTicks64() >= (u64)at) {
                const char *nx = list ? strchr(list, ',') : NULL;
                list = nx ? nx + 1 : NULL;
                at = list ? atoi(list) : 0;
                char fn[300] = "hr.raw";
                const char *pre = getenv(ENV("HRDUMPFILE"));
                if (pre) snprintf(fn, sizeof fn, "%s%d.raw", pre, k++);
                FILE *f = fopen(fn, "wb");
                if (f) { fwrite(MEM + src, 2, rt_hr_w * n * 240 * n, f); fclose(f); }
                f = fopen("lo.raw", "wb");
                if (f) { fwrite(MEM + dst, 2, 320 * 240, f); fclose(f); }
                rt_log("hrdump: %ux width %u\n", n, rt_hr_w * n);
            }
        }
    } else hr_ready = 0;
    rt_wrap_orig("N_hr_copy", NULL)();
}

/* presenter (video.c): the N x frame of the last copy, 15-bit x:1 r:5 g:5 b:5 */
int hires_frame16(const u16 **pix, int *w, int *h)
{
    /* only while TRILOGY runs: the movie player (DUKDOS, started from the game)
       draws its own 1x picture - the last N x frame of the game must not stay
       on screen over it (black movies with sound at 2x and up) */
    extern const char *rt_module;
    if (_stricmp(rt_module, "TRILOGY")) { hr_ready = 0; return 0; }
    if (!gpu_frame) { extern void gpu3d_frame_abort(void); gpu3d_frame_abort(); }
    if (!hr_ready || (hr_shown_n < 2 && hr_shown_w == 320 && !gpu_frame)) return 0;
    *pix = (const u16 *)(MEM + hr_shown_buf);
    *w = (int)(hr_shown_w * hr_shown_n);
    *h = 240 * (int)hr_shown_n;
    return 1;
}

/* the Internal Resolution menu is offered (video.c checks for this hook) */
int hires3d_frame(const u8 **pix, const u8 **mask, int *w, int *h) { (void)pix; (void)mask; (void)w; (void)h; return 0; }
int hires3d_scales(void) { return 0x7e; }

/* 44a444: textured quad.  Packets with the halfword at +22 set are screen
   overlays (HUD, menus, legal text): drawn on the whole screen at their raw
   320x240 coordinates (+0c/+0e, +14/+16, +1c/+1e, +24/+26) without the view
   scaling - scale them here */
static void N_pk_quad_impl(void)
{
    static const u8 o[] = {0x0c, 0x0e, 0x14, 0x16, 0x1c, 0x1e, 0x24, 0x26};
    if (RD16(cpu.r[R_EAX] + 0x22)) {
        int sw = gpu_2d_sw;
        if (gpu_frame && rt_hr_on) {   /* GPU renderer: a see-through overlay over software pixels only
                                          (no empty 8000h pixel under it) blends in software */
            u32 pk = cpu.r[R_EAX], n = rt_hr_n, fw = rt_hr_w * n, fh = 240 * n;
            s32 sh = hud_shift_pk(pk), x0 = 1 << 30, y0 = 1 << 30, x1 = -(1 << 30), y1 = -(1 << 30);
            for (int i = 0; i < 8; i += 2) {
                s32 x = ((s16)RD16(pk + o[i]) + sh) * (s32)n, y = (s16)RD16(pk + o[i + 1]) * (s32)n;
                if (x < x0) x0 = x; if (x > x1) x1 = x; if (y < y0) y0 = y; if (y > y1) y1 = y;
            }
            if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0; if (x1 >= (s32)fw) x1 = (s32)fw - 1; if (y1 >= (s32)fh) y1 = (s32)fh - 1;
            const u16 *p = (const u16 *)(MEM + (RD8(0x4ad574) ? HR_BUF1 : HR_BUF0));
            int empty = 0;
            for (s32 y = y0; y <= y1 && !empty; y++)
                for (s32 x = x0; x <= x1; x++) if (p[y * fw + x] == 0x8000) { empty = 1; break; }
            gpu_2d_sw = x1 >= x0 && y1 >= y0 && !empty;
        }
        gpu_2d++; scaled_call("N_pk_quad", o, 8); gpu_2d--;
        gpu_2d_sw = sw;
    }
    else rt_wrap_orig("N_pk_quad", NULL)();
}

/* 2D packets that draw texels 1:1 (sprites, bitmaps, gradient bars): at N x
   the packet is drawn at 1x into a scratch copy of the frame (pre-filled with
   the current picture, so blending sees the right background), and every
   pixel it changed becomes an N x N block of the N x frame */
#define HR_TMP 0x32000000u
static int lr_wide;   /* lowres_call: the scratch frame is the whole wide view (lines) */
static void lowres_call(const char *name, s32 x, s32 y, s32 w, s32 h)
{
    if (!rt_hr_on) { rt_wrap_orig(name, NULL)(); return; }
    /* the scratch frame is the 320x240 picture; in the wide frame it sits at
       column o (the HUD place) - or, for lines (projected tracers, lr_wide),
       the whole wide view at column 0 */
    u32 n = rt_hr_n, W = rt_hr_w, SW = lr_wide ? W : 320, SP = 2 * SW, o = lr_wide ? 0 : (u32)hud_shift_pk(cpu.r[R_EAX]), hb = RD8(0x4ad574) ? HR_BUF1 : HR_BUF0, hp = 2 * W * n, c = n / 2;
    {   /* drawn outside the frame pass (target not the N x frame): plain 1x */
        u32 base = RD32(0x4ad58c);
        if (base < hb || base >= hb + hp * 240 * n) {
            rt_hr_n = 1; rt_hr_w = 320; rt_hr_on = 0;
            rt_wrap_orig(name, NULL)();
            rt_hr_n = n; rt_hr_w = W; rt_hr_on = 1;
            return;
        }
    }
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > (s32)SW) w = (s32)SW - x;
    if (y + h > 240) h = 240 - y;
    if (w <= 0 || h <= 0) { RET(0); return; }
    for (s32 r = y; r < y + h; r++) {
        const u16 *s = (const u16 *)(MEM + hb + (r * n + c) * hp) + o * n + c;
        u16 *d = (u16 *)(MEM + HR_TMP + r * SP);
        for (s32 i = x; i < x + w; i++) d[i] = s[i * n];
    }
    static u16 before[576 * 240];
    for (s32 r = y; r < y + h; r++) memcpy(before + r * SW + x, MEM + HR_TMP + r * SP + x * 2, (size_t)w * 2);
    /* the view block at 1x on the scratch frame (the shrunk view keeps its offset) */
    u32 s58c = RD32(0x4ad58c), s198 = RD32(0x800198), s548 = RD32(0x4ad548), s54c = RD32(0x4ad54c),
        s294 = RD32(0x800294), s29c = RD32(0x80029c);
    u32 off = s58c - hb, orow = off / hp, ocol = (off % hp) / 2 / n;
    ocol = ocol > o ? ocol - o : 0;   /* (the view's left edge in the 320-wide picture) */
    u32 vw = s294 / n;
    if (vw > SW - ocol) vw = SW - ocol;
    WR32(0x4ad58c, HR_TMP + orow / n * SP + ocol * 2);
    WR32(0x800198, SP);
    WR32(0x4ad548, vw - 1);
    WR32(0x4ad54c, (s54c + 1) / n - 1);
    WR32(0x800294, vw);
    WR32(0x80029c, s29c / n);
    rt_hr_n = 1; rt_hr_w = SW; rt_hr_on = 0;
    rt_hr_k = HR_TMP;                 /* handlers that aim at the 1x buffer constant draw here too */
    rt_wrap_orig(name, NULL)();
    rt_hr_k = 0;
    rt_hr_n = n; rt_hr_w = W; rt_hr_on = 1;
    WR32(0x4ad58c, s58c); WR32(0x800198, s198); WR32(0x4ad548, s548); WR32(0x4ad54c, s54c);
    WR32(0x800294, s294); WR32(0x80029c, s29c);
    for (s32 r = y; r < y + h; r++) {
        const u16 *t = (const u16 *)(MEM + HR_TMP + r * SP);
        for (s32 i = x; i < x + w; i++) {
            if (t[i] == before[r * SW + i]) continue;
            for (u32 a = 0; a < n; a++) {
                u16 *d = (u16 *)(MEM + hb + (r * n + a) * hp) + (i + o) * n;
                for (u32 b = 0; b < n; b++) d[b] = t[i];
            }
        }
    }
}

/* 44cc90: sprite / bitmap: x,y at +0c/+0e, w,h at +14/+16 */
static void N_pk_sprt_impl(void)
{
    u32 pk = cpu.r[R_EAX];
    lowres_call("N_pk_sprt", (s16)RD16(pk + 0x0c), (s16)RD16(pk + 0x0e), (s16)RD16(pk + 0x14), (s16)RD16(pk + 0x16));
}

/* 44e53c: gradient bar: corners +0c/+0e .. +14 / +1e */
static void N_pk_bar_impl(void)
{
    u32 pk = cpu.r[R_EAX];
    s32 x0 = (s16)RD16(pk + 0x0c), y0 = (s16)RD16(pk + 0x0e), x1 = (s16)RD16(pk + 0x14), y1 = (s16)RD16(pk + 0x1e);
    lowres_call("N_pk_bar", x0, y0, x1 - x0 + 1, y1 - y0 + 1);
}

/* ---- spans longer than the drawers can take ----
   The span drawers count a span's pixels in an 8-bit register: the game keeps
   its polygons narrower than 256 pixels at 320x240, at N x they are N times
   wider.  Triangles (44b934) wider than SLICE N x pixels are clipped into
   vertical slices; x, y, u, v are linear over a triangle (affine texturing),
   so the slices draw exactly the original.  Axis-aligned rectangles (44abb4,
   billboards) that are too wide go the same way as two triangles. */
static int slice_w(void) { static int w; if (!w) { const char *e = getenv(ENV("SLICE")); w = e ? atoi(e) : 240; } return w; }
#define SLICE slice_w()
typedef struct { double x, y, u, v; } TV;   /* x in pixels, u/v in texels */
static u32 slice_regs[8];                  /* the rasterizer's register inputs (eax = texture source ...) */

static void tri_draw(const TV *a, const TV *b, const TV *c)
{
    const TV *t[3] = {a, b, c};
    /* the rasterizer takes its vertices top to bottom (y0 <= y1 <= y2), as the
       game's quads deliver them; compare the rounded y it will see */
    for (int i = 0; i < 2; i++)
        for (int j = 0; j < 2 - i; j++)
            if (lround(t[j]->y) > lround(t[j + 1]->y)) { const TV *x = t[j]; t[j] = t[j + 1]; t[j + 1] = x; }
    /* the rasterizer divides by the triangle's width at the middle vertex's row
       (whole pixels): slivers under a pixel there are skipped */
    {
        long y0 = lround(t[0]->y), y1 = lround(t[1]->y), y2 = lround(t[2]->y);
        double w;
        if (y0 == y2) return;
        if (y0 == y1) w = t[1]->x - t[0]->x;
        else if (y1 == y2) w = t[2]->x - t[1]->x;
        else w = t[0]->x + (t[2]->x - t[0]->x) * (double)(y1 - y0) / (double)(y2 - y0) - t[1]->x;
        if (fabs(w) < 1.0) return;
        if (getenv(ENV("PIECELOG")) && RD8(0x8002d0) == 5) {
            static int k;
            if (k++ < 40) rt_log("piece x %.2f %.2f %.2f y %ld %ld %ld\n", t[0]->x, t[1]->x, t[2]->x, y0, y1, y2);
        }
    }
    if (getenv(ENV("PIECEPX")) && (sweep_cur_yaw >= 0 || !getenv(ENV("PROBEYAW")))) {   /* AT_PIECEPX=x,y: log the pieces over that N x pixel */
        int px, py;
        if (sscanf(getenv(ENV("PIECEPX")), "%d,%d", &px, &py) == 2) {
            double d0 = (t[1]->x - t[0]->x) * (py - t[0]->y) - (t[1]->y - t[0]->y) * (px - t[0]->x);
            double d1 = (t[2]->x - t[1]->x) * (py - t[1]->y) - (t[2]->y - t[1]->y) * (px - t[1]->x);
            double d2 = (t[0]->x - t[2]->x) * (py - t[2]->y) - (t[0]->y - t[2]->y) * (px - t[2]->x);
            if ((d0 >= 0 && d1 >= 0 && d2 >= 0) || (d0 <= 0 && d1 <= 0 && d2 <= 0))
                rt_log("piece yaw %x: (%.1f,%.1f uv %.1f,%.1f) (%.1f,%.1f uv %.1f,%.1f) (%.1f,%.1f uv %.1f,%.1f)\n", sweep_cur_yaw,
                       t[0]->x, t[0]->y, t[0]->u, t[0]->v, t[1]->x, t[1]->y, t[1]->u, t[1]->v, t[2]->x, t[2]->y, t[2]->u, t[2]->v);
        }
    }
    /* The rasterizer takes y in whole rows and, when the middle vertex is near
       the top, extrapolates the short top edge's texture slope over the whole
       height (44b934: (y2-y0) * du/dy of edge 0-1): a piece's corner rounded
       by half a row then sampled far-off texels (a wrong patch of wall, the
       "pieces" of other textures).  The corners' u, v are taken from the
       triangle's own texture plane at the rounded rows, so the rasterizer's
       sums stay on that plane. */
    double ru[3], rv[3];
    {
        double ax = t[1]->x - t[0]->x, ay = t[1]->y - t[0]->y, bx = t[2]->x - t[0]->x, by = t[2]->y - t[0]->y;
        double det = ax * by - bx * ay;
        double au = t[1]->u - t[0]->u, bu = t[2]->u - t[0]->u, av = t[1]->v - t[0]->v, bv = t[2]->v - t[0]->v;
        if (getenv(ENV("NOUVFIX"))) det = 0;   /* (tests: the old rounding) */
        double dudy = fabs(det) > 1e-3 ? (bu * ax - au * bx) / det : 0, dvdy = fabs(det) > 1e-3 ? (bv * ax - av * bx) / det : 0;
        for (int i = 0; i < 3; i++) {
            double dy = (double)lround(t[i]->y) - t[i]->y;
            ru[i] = t[i]->u + dudy * dy;
            rv[i] = t[i]->v + dvdy * dy;
        }
    }
    for (int i = 0; i < 3; i++) {
        WR32(0x800210 + i * 4, (u32)(s32)lround(t[i]->x * 65536.0));
        WR32(0x800220 + i * 4, (u32)(s32)lround(t[i]->y));
        WR32(0x800238 + i * 4, (u32)(s32)lround(ru[i] * 65536.0));
        WR32(0x800200 + i * 4, (u32)(s32)lround(rv[i] * 65536.0));
    }
    u32 at;
    void (*f)(void) = rt_wrap_orig("N_tri", &at);
    for (int i = 0; i < 8; i++) if (i != R_ESP) cpu.r[i] = slice_regs[i];
    cpu.r[R_ESP] -= 4;                 /* a nested call: the original pops its return address */
    WR32(cpu.r[R_ESP], at);
    f();
}

static int clip_x(const TV *in, int n, TV *out, double lim, int keep_ge)
{
    int m = 0;
    for (int i = 0; i < n; i++) {
        const TV *p = &in[i], *q = &in[(i + 1) % n];
        int pin = keep_ge ? p->x >= lim : p->x <= lim, qin = keep_ge ? q->x >= lim : q->x <= lim;
        if (pin) out[m++] = *p;
        if (pin != qin) {
            double t = (lim - p->x) / (q->x - p->x);
            TV r = {lim, p->y + (q->y - p->y) * t, p->u + (q->u - p->u) * t, p->v + (q->v - p->v) * t};
            out[m++] = r;
        }
    }
    return m;
}

static int clip_y(const TV *in, int n, TV *out, double lim, int keep_ge)
{
    int m = 0;
    for (int i = 0; i < n; i++) {
        const TV *p = &in[i], *q = &in[(i + 1) % n];
        int pin = keep_ge ? p->y >= lim : p->y <= lim, qin = keep_ge ? q->y >= lim : q->y <= lim;
        if (pin) out[m++] = *p;
        if (pin != qin) {
            double t = (lim - p->y) / (q->y - p->y);
            TV r = {p->x + (q->x - p->x) * t, lim, p->u + (q->u - p->u) * t, p->v + (q->v - p->v) * t};
            out[m++] = r;
        }
    }
    return m;
}

/* the drawers take shapes up to the 320x240 screen's size: wider or taller
   triangles (and any crossing the left edge, where their own clip goes wrong
   at N x) are cut into tiles of SLICE x SLICE */
static int tri_fits(const TV v[3])
{
    double xl = v[0].x, xh = v[0].x, yl = v[0].y, yh = v[0].y;
    for (int i = 1; i < 3; i++) {
        if (v[i].x < xl) xl = v[i].x; if (v[i].x > xh) xh = v[i].x;
        if (v[i].y < yl) yl = v[i].y; if (v[i].y > yh) yh = v[i].y;
    }
    /* inside one cell of a fixed grid: neighbours that share an edge cut it at
       the same points (rounded y), so no seams open between them */
    return xl >= 0 && floor(xl / SLICE) == floor((xh - 1e-6) / SLICE) && floor(yl / SLICE) == floor((yh - 1e-6) / SLICE);
}

static void tri_sliced(TV v[3])
{
    if (tri_fits(v)) { tri_draw(&v[0], &v[1], &v[2]); return; }
    double xl = v[0].x, xh = v[0].x, yl = v[0].y, yh = v[0].y;
    for (int i = 1; i < 3; i++) {
        if (v[i].x < xl) xl = v[i].x; if (v[i].x > xh) xh = v[i].x;
        if (v[i].y < yl) yl = v[i].y; if (v[i].y > yh) yh = v[i].y;
    }
    double w = (s32)RD32(0x4ad548) + 1, h = (s32)RD32(0x4ad54c) + 1;
    if (xl < 0) xl = 0;
    if (xh > w) xh = w;
    if (yl < 0) yl = 0;
    if (yh > h) yh = h;
    for (double y0 = floor(yl / SLICE) * SLICE; y0 < yh; y0 += SLICE) {
        TV a[10], b[10];
        int n = clip_y(v, 3, a, y0, 1);
        n = clip_y(a, n, b, y0 + SLICE, 0);
        if (n < 3) continue;
        for (double x0 = floor(xl / SLICE) * SLICE; x0 < xh; x0 += SLICE) {
            TV c[12], d[14];
            int m = clip_x(b, n, c, x0, 1);
            m = clip_x(c, m, d, x0 + SLICE, 0);
            for (int i = 1; i + 1 < m; i++) tri_draw(&d[0], &d[i], &d[i + 1]);
        }
    }
}

/* 44b934: triangle, vertices x 800210.. (16.16), y 800220.., u 800238.. and
   v 800200.. (16.16); eax = packet (kept) */
static void probe(const char *what)
{   /* AT_PROBE=x,y: log the rasterizer calls whose box holds that N x pixel */
    static int px = -2, py;
    if (px == -2) { const char *e = getenv(ENV("PROBE")); px = -1; if (e) sscanf(e, "%d,%d", &px, &py); }
    if (px < 0) return;
    s32 x0 = 1 << 30, x1 = -(1 << 30), y0 = 1 << 30, y1 = -(1 << 30);
    int rect = what[0] == 'r';
    for (int i = 0; i < 3; i++) {
        s32 x = (s32)RD32(0x800210 + i * 4), y = (s32)RD32(0x800220 + i * 4);
        if (!rect) x >>= 16;
        if (x < x0) x0 = x; if (x > x1) x1 = x; if (y < y0) y0 = y; if (y > y1) y1 = y;
    }
    if (px < x0 || px > x1 || py < y0 || py > y1) return;
    static int k;
    {   /* AT_PROBEYAW=hex: only in that AT_SWEEP frame */
        const char *py2 = getenv(ENV("PROBEYAW"));
        if (py2 && (int)strtol(py2, NULL, 16) != sweep_cur_yaw) return;
        if (py2) k = 0;
    }
    if (k++ > 60) return;
    rt_log("probe %s mode %u eax %08x c6 %02x 230 %08x 234 %08x 1a0 %08x 1e0 %08x 26c %08x 248 %08x 268 %08x 27c %08x x %d..%d y %d..%d\n", what,
           RD8(0x8002d0), cpu.r[R_EAX], RD8(0x8002c6), RD32(0x800230), RD32(0x800234), RD32(0x8001a0), RD32(0x8001e0),
           RD32(0x80026c), RD32(0x800248), RD32(0x800268), RD32(0x80027c), x0, x1, y0, y1);
}

/* nearclip.c: a polygon clipped at the near plane (view pixels, texels), as
   a fan of triangles through the sliced path */
void hr_draw_poly(const double *x, const double *y, const double *u, const double *v, const double *z, int n)
{
    { extern int gpu_capture_poly(const double *, const double *, const double *, const double *, const double *, int); if (gpu_capture_poly(x, y, u, v, z, n)) return; }
    TV t[3];
    for (int i = 1; i + 1 < n; i++) {
        int k[3] = {0, i, i + 1};
        for (int j = 0; j < 3; j++) { t[j].x = x[k[j]]; t[j].y = y[k[j]]; t[j].u = u[k[j]]; t[j].v = v[k[j]]; }
        tri_sliced(t);
    }
}

/* AT_CULLLOG: the triangles dropped as "thrown across the screen", by what
   the corner lookup knows (holes in walls near the camera?) */
int nearclip_all_in_front(void);
static void cull_log(const TV *v)
{
    static int on = -1, nall, nfront, nbehind, nunk; static u64 t0;
    if (on < 0) on = getenv(ENV("CULLLOG")) != NULL;
    if (!on) return;
    extern void nearclip_info(int *nv, int *behind);
    int nv, b;
    nearclip_info(&nv, &b);
    nall++;
    if (nv < 3) nunk++; else if (b == nv) nbehind++; else if (b) { nfront++; static int k; if (k++ < 10) rt_log("cull: mixed corners (%d of %d behind) not clipped: %.0f,%.0f %.0f,%.0f %.0f,%.0f\n", b, nv, v[0].x, v[0].y, v[1].x, v[1].y, v[2].x, v[2].y); } else nfront++;
    if (nv >= 3 && !b) { static int k; if (k++ < 20) rt_log("cull: all corners in front: %.0f,%.0f %.0f,%.0f %.0f,%.0f\n", v[0].x, v[0].y, v[1].x, v[1].y, v[2].x, v[2].y); }
    u64 t = SDL_GetTicks64();
    if (t - t0 > 3000) { rt_log("cull: %d dropped (%d in front or mixed, %d all behind, %d unknown)\n", nall, nfront, nbehind, nunk); nall = nfront = nbehind = nunk = 0; t0 = t; }
}

static void tri_impl(void)
{
    gpu_tex = cpu.r[R_EAX];
    {   /* a triangle across the camera's near plane: drawn clipped (nearclip.c) */
        extern int nearclip_tri(const double *xs, const double *ys, const double *us, const double *vs);
        double xs[3], ys[3], us[3], vs[3];
        for (int i = 0; i < 3; i++) {
            xs[i] = (double)((s32)RD32(0x800210 + i * 4) >> 16);
            if (nbigx) big_x(RD32(0x800210 + i * 4), &xs[i]);
            ys[i] = (s32)RD32(0x800220 + i * 4);
            us[i] = (s32)RD32(0x800238 + i * 4) / 65536.0;
            vs[i] = (s32)RD32(0x800200 + i * 4) / 65536.0;
        }
        memcpy(slice_regs, cpu.r, sizeof slice_regs);
        if (nearclip_tri(xs, ys, us, vs)) {
            for (int i = 0; i < 8; i++) if (i != R_ESP) cpu.r[i] = slice_regs[i];
            tri_path = "nearclip";
            RET(0);
            return;
        }
    }
    {   /* GPU renderer: the triangle to Direct3D instead (gpu3d.c) */
        extern int gpu_on(void), gpu3d_capturing(void);
        if (gpu_on() && gpu3d_capturing() && rt_hr_on && gpu_2d_ok()) {
            extern double nearclip_depth(double x, double y);
            double x[3], y[3], u[3], v[3], z[3];
            int flat = 0;
            for (int i = 0; i < 3; i++) {
                double xi = (s32)RD32(0x800210 + i * 4) >> 16;
                x[i] = (s32)RD32(0x800210 + i * 4) / 65536.0;
                if (nbigx && big_x(RD32(0x800210 + i * 4), &x[i])) xi = x[i];
                y[i] = (s32)RD32(0x800220 + i * 4);
                u[i] = (s32)RD32(0x800238 + i * 4) / 65536.0;
                v[i] = (s32)RD32(0x800200 + i * 4) / 65536.0;
                z[i] = nearclip_depth(xi, y[i]);
                if (z[i] <= 0) flat = 1;
            }
            {   /* AT_ZSTAT: triangles by corners with depth (0..3), the packet's corner count */
                static int on = -1; static int cnt[4][5]; static u64 t0;
                if (on < 0) on = getenv(ENV("ZSTAT")) != NULL;
                if (on && !gpu_2d) {
                    extern int nearclip_nv(void);
                    int k = (z[0] > 0) + (z[1] > 0) + (z[2] > 0), nv = nearclip_nv();
                    cnt[k][nv < 0 ? 0 : nv > 4 ? 4 : nv]++;
                    u64 t = SDL_GetTicks64();
                    if (t - t0 > 3000) {
                        rt_log("zstat (rows: corners with depth 0..3, cols: packet corners 0..4)\n");
                        for (int r = 0; r < 4; r++) rt_log("  %d: %6d %6d %6d %6d %6d\n", r, cnt[r][0], cnt[r][1], cnt[r][2], cnt[r][3], cnt[r][4]);
                        memset(cnt, 0, sizeof cnt); t0 = t;
                    }
                }
            }
            {   /* 44b934's own rejects (as the sliced path below): a triangle reaching past both the
                   left and right edge, or from above -64 to below 281 rows - corners behind the
                   camera thrown across the screen; the game never draws these */
                double wl = (double)rt_hr_w * rt_hr_n - 1;
                int r = 0, l = 0, t = 0, b2 = 0;
                for (int i = 0; i < 3; i++) {
                    if (x[i] > wl) r = 1;
                    if (x[i] < 0) l = 1;
                    if (y[i] < -64.0 * rt_hr_n) t = 1;
                    if (y[i] > 281.0 * rt_hr_n) b2 = 1;
                }
                if (((r && l) || (t && b2)) && !getenv(ENV("NOCULL")) && !nearclip_all_in_front()) { tri_path = "cull"; RET(0); return; }
            }
            if (gpu_capture_poly(x, y, u, v, flat ? NULL : z, 3)) { tri_path = "gpu"; RET(0); return; }
        }
    }
    if (getenv(ENV("M5LOG")) && RD8(0x8002d0) == 5) {
        static int k;
        if (k++ < 12) rt_log("m5 x %d %d %d y %d %d %d c6 %02x\n", (s32)RD32(0x800210) >> 16, (s32)RD32(0x800214) >> 16, (s32)RD32(0x800218) >> 16,
                             (s32)RD32(0x800220), (s32)RD32(0x800224), (s32)RD32(0x800228), RD8(0x8002c6));
    }
    if (!rt_hr_on) { rt_wrap_orig("N_tri", NULL)(); return; }
    TV v[3];
    int big = 0;
    for (int i = 0; i < 3; i++) {
        v[i].x = (s32)RD32(0x800210 + i * 4) / 65536.0;
        if (nbigx && big_x(RD32(0x800210 + i * 4), &v[i].x)) big = 1;
        v[i].y = (s32)RD32(0x800220 + i * 4);
        v[i].u = (s32)RD32(0x800238 + i * 4) / 65536.0;
        v[i].v = (s32)RD32(0x800200 + i * 4) / 65536.0;
    }
    if (!big && tri_fits(v)) { rt_wrap_orig("N_tri", NULL)(); return; }
    {   /* 44b934's own rejects, which the pieces would no longer hit: a triangle
           reaching past both the left and right edge, or from above -64 to
           below 281 rows (320x240 units; behind-the-camera geometry) */
        double wl = (double)rt_hr_w * rt_hr_n - 1;
        int r = 0, l = 0, t = 0, b2 = 0;
        for (int i = 0; i < 3; i++) {
            if (v[i].x > wl) r = 1;
            if (v[i].x < 0) l = 1;
            if (v[i].y < -64.0 * rt_hr_n) t = 1;
            if (v[i].y > 281.0 * rt_hr_n) b2 = 1;
        }
        if (((r && l) || (t && b2)) && !getenv(ENV("NOCULL")) && !nearclip_all_in_front()) { cull_log(v); tri_path = "cull"; RET(0); return; }
    }
    memcpy(slice_regs, cpu.r, sizeof slice_regs);
    tri_path = big ? "slice-big" : "slice";
    if (getenv(ENV("SLICELOG"))) {
        static int k;
        if (k++ < 40) {
            rt_log("slice mode %u eax %08x |", RD8(0x8002d0), cpu.r[R_EAX]);
            for (u32 a = 0x800190; a < 0x800250; a += 4) rt_log(" %08x", RD32(a));
            rt_log("\n");
        }
    }
    tri_sliced(v);
    for (int i = 0; i < 8; i++) if (i != R_ESP) cpu.r[i] = slice_regs[i];
    RET(0);
}

/* 44abb4: axis-aligned rectangle x 800210..800214, y 800220..800228 (pixels),
   u 800238..80023c across, v 800200..800208 down (texels) */
static void rect_impl(void)
{
    gpu_tex = cpu.r[R_EAX];
    s32 x0 = (s32)RD32(0x800210), x1 = (s32)RD32(0x800214), y0 = (s32)RD32(0x800220), y1 = (s32)RD32(0x800228);
    {   /* GPU renderer: as two triangles (sprites: their corners' depth when projected) */
        extern int gpu_on(void), gpu3d_capturing(void);
        if (gpu_on() && gpu3d_capturing() && rt_hr_on && gpu_2d_ok()) {
            extern double nearclip_depth(double x, double y);
            double u0 = (s32)RD32(0x800238), u1 = (s32)RD32(0x80023c), v0 = (s32)RD32(0x800200), v1 = (s32)RD32(0x800208);
            double z00 = nearclip_depth(x0, y0), z10 = nearclip_depth(x1, y0), z01 = nearclip_depth(x0, y1), z11 = nearclip_depth(x1, y1);
            int flat = !(z00 > 0 && z10 > 0 && z01 > 0 && z11 > 0);
            double ax[3] = {x0, x1, x0}, ay[3] = {y0, y0, y1}, au[3] = {u0, u1, u0}, av[3] = {v0, v0, v1}, az[3] = {z00, z10, z01};
            double bx[3] = {x1, x1, x0}, by[3] = {y0, y1, y1}, bu[3] = {u1, u1, u0}, bv[3] = {v0, v1, v1}, bz[3] = {z10, z11, z01};
            if (y1 < 0 || y0 > (s32)RD32(0x4ad54c) || x0 > (s32)RD32(0x4ad548) || x1 < 0 || x0 == x1) { RET(0); return; }   /* 44abb4's own rejects */
            if (gpu_capture_poly(ax, ay, au, av, flat ? NULL : az, 3)) { gpu_capture_poly(bx, by, bu, bv, flat ? NULL : bz, 3); RET(0); return; }
        }
    }
    if (!rt_hr_on || (x1 - x0 <= SLICE && y1 - y0 <= SLICE && x0 >= 0)) { rt_wrap_orig("N_rect", NULL)(); return; }
    /* 44abb4's own rejects */
    if (y1 < 0 || y0 > (s32)RD32(0x4ad54c) || x0 > (s32)RD32(0x4ad548) || x1 < 0 || x0 == x1) { RET(0); return; }
    double u0 = (s32)RD32(0x800238), u1 = (s32)RD32(0x80023c), v0 = (s32)RD32(0x800200), v1 = (s32)RD32(0x800208);
    memcpy(slice_regs, cpu.r, sizeof slice_regs);
    TV a[3] = {{x0, y0, u0, v0}, {x1, y0, u1, v0}, {x0, y1, u0, v1}};
    TV b[3] = {{x1, y0, u1, v0}, {x1, y1, u1, v1}, {x0, y1, u0, v1}};
    tri_sliced(a);
    tri_sliced(b);
    for (int i = 0; i < 8; i++) if (i != R_ESP) cpu.r[i] = slice_regs[i];
    RET(0);
}

/* AT_PROBE=x,y (N x pixel): log every triangle / rectangle that changes it */
static u16 *probe_px(void)
{
    static int px = -2, py;
    if (px == -2) { const char *e = getenv(ENV("PROBE")); px = -1; if (e) sscanf(e, "%d,%d", &px, &py); }
    if (px < 0) return NULL;
    u32 n = rt_hr_n, b = rt_hr_on ? (RD8(0x4ad574) ? HR_BUF1 : HR_BUF0) : (RD8(0x4ad574) ? BUF1 : BUF0);
    return (u16 *)(MEM + b + (u32)py * 2 * rt_hr_w * n + (u32)px * 2);
}
static void probed(void (*f)(void), const char *what)
{
    if (cmp_log && cmp_f) {
        static int idx;
        s32 x[3], y[3];
        int raw = what[0] == 'r';
        for (int i = 0; i < 3; i++) { x[i] = (s32)RD32(0x800210 + i * 4); y[i] = (s32)RD32(0x800220 + i * 4); if (!raw && what[0] == 't') x[i] >>= 16; }
        tri_path = "orig";
        f();
        fprintf(cmp_f, "%s mode %u eax %08x n %u x %d %d %d y %d %d %d path %s\n", what, RD8(0x8002d0), cpu.r[R_EAX], rt_hr_n,
                x[0], x[1], x[2], y[0], y[1], y[2], tri_path);
        (void)idx;
        return;
    }
    u16 *pp = probe_px();
    { static int at = -1; if (at < 0) { const char *e = getenv(ENV("PROBE_AT")); at = e ? atoi(e) : 0; }
      if (pp && SDL_GetTicks64() < (u64)at) pp = NULL; }
    {   /* AT_PROBEYAW=hex: only in that AT_SWEEP frame */
        const char *py2 = getenv(ENV("PROBEYAW"));
        if (pp && py2 && (int)strtol(py2, NULL, 16) != sweep_cur_yaw) pp = NULL;
    }
    if (!pp) { f(); return; }
    char ncb[200] = "";
    if (getenv(ENV("PROBEYAW")) && what[0] == 't') { extern void nearclip_dbg(char *, int); nearclip_dbg(ncb, sizeof ncb); }
    u16 before = *pp;
    u32 mode = RD8(0x8002d0), eax = cpu.r[R_EAX];
    s32 x[3], y[3];
    for (int i = 0; i < 3; i++) { x[i] = (s32)RD32(0x800210 + i * 4); y[i] = (s32)RD32(0x800220 + i * 4); }
    f();
    if (*pp != before) {
        static int k;
        if (k++ < 80) rt_log("probe %s %04x->%04x mode %u eax %08x x %d %d %d y %d %d %d\n", what, before, *pp, mode, eax,
                             x[0], x[1], x[2], y[0], y[1], y[2]);
        if (*ncb && k < 80) rt_log("  %s\n", ncb);
    }
}
void N_tri(void) { probed(tri_impl, "tri"); }
void N_rect(void) { probed(rect_impl, "rect"); }
void N_pk_sprt(void) { probed(N_pk_sprt_impl, "sprt"); }
void N_pk_bar(void) { probed(N_pk_bar_impl, "bar"); }
void N_pk_tile(void) { probed(N_pk_tile_impl, "tile"); }
void N_pk_quad(void) { probed(N_pk_quad_impl, "quad"); }
void N_pk_4498dc(void) { probed(N_pk_4498dc_impl, "4498dc"); }
void N_pk_449dd0(void) { probed(N_pk_449dd0_impl, "449dd0"); }
void N_pk_f3(void) { probed(N_pk_f3_impl, "f3"); }

/* 44960c: line (radar, HUD): it steps rows by a computed y*640, so at N x it
   is drawn at 1x and its pixels become N x N blocks */
/* (lines are projected 3D points - tracers, projectiles, 42d3e4 - already in
   the wide view's coordinates, no HUD shift.  44960c steps rows by a fixed
   640 bytes, so at N x / wide it is drawn here: the same Bresenham line in
   view units (x * view width / 320 at 4:3, / W in the wide view), colour
   7BC0h, clipped to the view, each point an N x N block) */
static void line_native(u32 pk)
{
    u32 n = rt_hr_n, W = rt_hr_w, hb = RD8(0x4ad574) ? HR_BUF1 : HR_BUF0, hp = 2 * W * n;
    u32 base = RD32(0x4ad58c);
    s32 vw = (s32)(RD32(0x800294) / n), vh = (s32)(RD32(0x80029c) / n);
    u32 off = base - hb, orow = off / hp, ocol = (off % hp) / 2;
    s32 x0 = (s16)RD16(pk + 0x0c) * vw / (s32)W, y0 = (s16)RD16(pk + 0x0e) * vh / 240;
    s32 x1 = (s16)RD16(pk + 0x14) * vw / (s32)W, y1 = (s16)RD16(pk + 0x16) * vh / 240;
    s32 dx = abs(x1 - x0), dy = -abs(y1 - y0), sx = x0 < x1 ? 1 : -1, sy = y0 < y1 ? 1 : -1, err = dx + dy;
    for (int guard = 0; guard < 4096; guard++) {
        if (x0 >= 0 && x0 < vw && y0 >= 0 && y0 < vh)
            for (u32 a = 0; a < n; a++) {
                u16 *d = (u16 *)(MEM + hb + (orow + (u32)y0 * n + a) * hp) + ocol + (u32)x0 * n;
                for (u32 b = 0; b < n; b++) d[b] = 0x7bc0;
            }
        if (x0 == x1 && y0 == y1) break;
        s32 e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
    RET(0);
}

static void N_pk_line_impl(void)
{
    if (getenv(ENV("LINELOG"))) {
        static int k;
        u32 pk = cpu.r[R_EAX];
        if (k++ < 300) rt_log("line t %llu %d,%d-%d,%d W %u\n", (unsigned long long)SDL_GetTicks64(), (s16)RD16(pk + 0x0c), (s16)RD16(pk + 0x0e),
                              (s16)RD16(pk + 0x14), (s16)RD16(pk + 0x16), rt_hr_w);
    }
    if (!rt_hr_on) { rt_wrap_orig("N_pk_line", NULL)(); return; }
    {   /* outside the frame pass (target not the N x frame): the game's own 1x line */
        u32 n = rt_hr_n, W = rt_hr_w, hb = RD8(0x4ad574) ? HR_BUF1 : HR_BUF0, base = RD32(0x4ad58c);
        if (base < hb || base >= hb + 2 * W * n * 240 * n) { lowres_call("N_pk_line", 0, 0, 320, 240); return; }
    }
    line_native(cpu.r[R_EAX]);
}
void N_pk_line(void) { probed(N_pk_line_impl, "line"); }

/* 44b818: sprite (x,y at +0c/+0e, size from its texture header): drawn at 1x,
   blocks into the N x frame */
static void N_pk_sprite2_impl(void) { lowres_call("N_pk_sprite2", 0, 0, 320, 240); }
void N_pk_sprite2(void) { probed(N_pk_sprite2_impl, "sprite2"); }

/* tools/subst_trilogy.txt 425679 ...: the face-list loops' type check.
   AT_FACELOG=1: per frame, how many faces of the blended types (8 + n: drawn
   50 % see-through, 44b5cc) were drawn */
static u32 face_count[0x24];
u32 rt_cur_face_type;   /* the face being built (nearclip.c) */
u32 rt_face_type(u32 t)
{
    rt_cur_face_type = t;
    if (t < 0x24) face_count[t]++;
    return 0;
}
void face_log_frame(void)
{
    static int on = -1;
    if (on < 0) on = getenv(ENV("FACELOG")) != NULL;
    if (on) {
        u32 b = face_count[4] + face_count[12] + face_count[13] + face_count[14];
        {   u32 mv = 0;
            for (int i = 26; i < 0x23; i++) mv += face_count[i];
            if (mv) rt_log("faces: moving %u at %x,%x yaw %x\n", mv, RD16(0x4b0a48), RD16(0x4b0a4c), RD16(0x4b0a52));
        }
        { static int k; if (k++ % 60 == 0) { rt_log("faces all:"); for (int i = 0; i < 0x24; i++) if (face_count[i]) rt_log(" %d:%u", i, face_count[i]); rt_log("\n"); } }
        if (b) rt_log("faces: yaw %x type4 %u type12 %u type13 %u type14 %u\n", RD16(0x4b0a52), face_count[4], face_count[12], face_count[13], face_count[14]);
    }
    memset(face_count, 0, sizeof face_count);
}

/* 43c6f4 (wrap, tests): AT_OBJLOG=1 logs each 3D object drawn once (record,
   position shorts +0/+2/+4, model pointer +1c) */
void N_obj3d(void)
{
    static u32 seen[512];
    static int ns, on = -1;
    if (on < 0) on = getenv(ENV("OBJLOG")) != NULL;
    if (on) {
        u32 o = cpu.r[R_EAX];
        int k;
        for (k = 0; k < ns; k++) if (seen[k] == o) break;
        if (k == ns && ns < 512) {
            seen[ns++] = o;
            rt_log("obj3d %08x: %d %d %d %d model %08x +12 %04x\n", o, (s16)RD16(o), (s16)RD16(o + 2), (s16)RD16(o + 4), (s16)RD16(o + 6), RD32(o + 0x1c), RD16(o + 0x12));
        }
    }
    rt_wrap_orig("N_obj3d", NULL)();
}

/* ---- GPU renderer (src/rt/gpu3d.c): the rasterizer's triangles to Direct3D ----
   [game] GpuRender=1 (or AT_GPU=1): every triangle / rectangle the game sends
   to 44b934 / 44abb4 in the frame pass is handed to the GPU in drawing order
   with a 256-colour palette worked out from the game's own tables for that
   triangle - the colours are the software drawers' exactly.  Untextured modes
   (5, 6) and the other packets (sprites, bars, lines) stay software, over it. */
extern int gpu3d_capturing(void);
extern int gpu3d_palette(const u32 *argb);
extern int gpu3d_tri(u32 page, int blend, int row, const float *x, const float *y, const float *rhw, const float *u, const float *v);
static int gpu_cached = -1;
void gpu_refresh(void)   /* once per frame (N_hr_frame): the setting may change from the menu */
{
    static int env = -2;
    if (env == -2) env = getenv(ENV("GPU")) ? atoi(getenv(ENV("GPU"))) : -1;
    gpu_cached = env >= 0 ? env : settings_int("game", "GpuRender", 1, 0, 1);
}
int gpu_on(void)
{
    if (gpu_cached < 0) gpu_refresh();
    return gpu_cached;
}

u32 rt_gpu_fill(void) { return (u32)gpu_frame; }

/* tools/subst_trilogy.txt 443131: the automap builder (443070) marks a cell
   red when it holds an object (kind at cell +0c >= 14h) - also the scenery
   the game loads as "no damage" (flag bit 0, e.g. level 4's nine empty
   lockers of kinds 24 / 26 / 32), which can never be opened.  [game]
   FixAutomap=1 (default): such a cell is drawn as plain floor (the compare
   gets ffh: "not an object").  0 = the original map. */
u32 rt_automap_kind(u32 cell)
{
    static int on = -1;
    if (on < 0) on = settings_int("game", "FixAutomap", 1, 0, 1);
    if (!on) return 0x14;
    u32 kind = RD8(cell + 0xc), pool = RD32(0x647c2c);
    if (!pool || kind < 0x14 || kind == 0xff) return 0x14;
    u32 obj = pool + RD8(cell + 4) * 0x28u;
    return RD8(obj + 0x18) == kind && (RD8(obj + 0x19) & 1) ? 0xffu : 0x14u;
}

static u32 c15(u32 c) { u32 r = (c >> 10) & 31, g = (c >> 5) & 31, b = c & 31; return 0xff000000u | (r << 3 | r >> 2) << 16 | (g << 3 | g >> 2) << 8 | (b << 3 | b >> 2); }

/* the drawers' table bases (the displacements in their code templates) */
#define TB(a) RD32(a)
static void pal_mode(int mode, u32 *out)
{
    {   static int k;
        if (getenv(ENV("GPULOG")) && k++ < 12)
            rt_log("pal: mode %d 230 %08x 234 %08x 1a0 %08x 1e0 %08x 160 %08x | t0 %08x t1 %08x t4 %08x %08x %08x t2 %08x %08x %08x %08x %08x %08x\n", mode,
                   RD32(0x800230), RD32(0x800234), RD32(0x8001a0), RD32(0x8001e0), RD32(0x800160), TB(0x45de44), TB(0x45e1a8), TB(0x45dab7), TB(0x45dabe), TB(0x45dac6),
                   TB(0x45d336), TB(0x45d33c), TB(0x45d342), TB(0x45d349), TB(0x45d350), TB(0x45d357));
    }
    u32 l0 = RD32(0x800230), l1 = RD32(0x800234), l2 = RD32(0x8001a0), cl = RD32(0x8001e0);
    if (mode == 0 || mode == 1) {
        u32 t = l0 + TB(mode ? 0x45e1a8 : 0x45de44);
        for (int b = 0; b < 256; b++) {
            u32 c = RD16(t + b * 2);
            out[b] = (mode == 1 && !c) ? 0 : c15(c);
        }
        return;
    }
    if (mode == 6) {   /* untextured, 50 % blend: the colour of index 2 (45ee32 "mov bl, 2"; tables 45ec3b / 45ec42) */
        u32 b = 2, ta = TB(0x45ec3b), tb = TB(0x45ec42), tk = TB(0x45ec4a);
        u32 c = !RD16(tk + b * 2) ? 0 : c15((RD32(ta + b * 8) & 0x7c1f) | (RD32(tb + b * 8) & 0x3e0));
        for (int i = 0; i < 256; i++) out[i] = c;
        return;
    }
    if (mode == 4) {
        u32 ta = cl + TB(0x45dab7), tb = cl + TB(0x45dabe), tk = (cl >> 2) + TB(0x45dac6);
        for (int b = 0; b < 256; b++)
            out[b] = !RD16(tk + b * 2) ? 0 : c15((RD32(ta + b * 8) & 0x7c1f) | (RD32(tb + b * 8) & 0x3e0));
        return;
    }
    /* 2, 3, 7: per-texel components, each through its channel's light table */
    u32 la, lb, lc, ca, cb, cc, key = 0;
    if (mode == 2)      { la = TB(0x45d336); lb = TB(0x45d33c); lc = TB(0x45d342); ca = TB(0x45d349); cb = TB(0x45d350); cc = TB(0x45d357); }
    else if (mode == 3) { la = TB(0x45d6d6); lb = TB(0x45d6dc); lc = TB(0x45d6e2); ca = TB(0x45d6e9); cb = TB(0x45d6f0); cc = TB(0x45d6f7); key = (cl >> 1) + TB(0x45d6ff); }
    else                { la = TB(0x45c66e); lb = TB(0x45c674); lc = TB(0x45c67a); ca = TB(0x45c681); cb = TB(0x45c688); cc = TB(0x45c68f); key = (cl >> 1) + TB(0x45c697); }
    la += l0; lb += l1; lc += l2; ca += cl; cb += cl; cc += cl;
    for (int b0 = 0; b0 < 256; b0++) {
        u32 b = (mode == 7 && b0 == 3) ? RD8(0x4ac39c) : (u32)b0;
        if (key && !RD16(key + b * 2)) { out[b0] = 0; continue; }
        u32 c = RD32(la + RD8(ca + b * 4)) | RD32(lb + RD8(cb + b * 4)) | RD32(lc + RD8(cc + b * 4));
        out[b0] = c15(c & 0xffff);
    }
}

/* this frame's palettes, by what makes them */
static struct { u32 k[6]; int row; } prow[4096];
static u32 prow_gen_of[4096];
static int gpu_row(int mode)
{
    u32 k[6] = {(u32)mode, RD32(0x800230), RD32(0x800234), RD32(0x8001a0), RD32(0x8001e0), mode == 7 ? RD8(0x4ac39c) : 0};
    if (mode < 2 ) k[2] = k[3] = 0;
    if (mode == 4) k[1] = k[2] = k[3] = 0;
    if (mode < 4 && mode < 2) k[4] = 0;
    u32 h = (k[0] * 31 + k[1]) * 2654435761u ^ (k[2] * 40503u + k[3] * 97u + k[4] * 131u + k[5]);
    for (u32 i = h & 4095, n = 0; n < 4096; i = (i + 1) & 4095, n++) {
        if (prow_gen_of[i] != prow_gen) {
            static u32 pal[256];
            pal_mode(mode, pal);
            int r = gpu3d_palette(pal);
            if (r < 0) return -1;
            memcpy(prow[i].k, k, sizeof k); prow[i].row = r; prow_gen_of[i] = prow_gen;
            return r;
        }
        if (!memcmp(prow[i].k, k, sizeof k)) return prow[i].row;
    }
    return -1;
}

static int gpu_mode_ok(int mode) { return mode <= 4 || mode == 6 || mode == 7; }

/* capture one triangle (frame pixels, texels); z: camera depth per corner (0 = flat) */
static int gpu_capture(const double *x, const double *y, const double *u, const double *v, const double *z)
{
    int mode = RD8(0x8002d0);
    if (!gpu_mode_ok(mode)) return 0;
    int row = gpu_row(mode);
    if (row < 0) return 0;
    float fx[3], fy[3], fr[3], fu[3], fv[3];
    for (int i = 0; i < 3; i++) {
        fx[i] = (float)x[i]; fy[i] = (float)y[i]; fu[i] = (float)u[i]; fv[i] = (float)v[i];
        fr[i] = (z && z[0] > 0 && z[1] > 0 && z[2] > 0) ? (float)(256.0 / z[i]) : 1.0f;
    }
    {   static int k3, k2, kf, lg = -1;
        if (lg < 0) lg = getenv(ENV("GPULOG")) != NULL;
        if (z && z[0] > 0 && z[1] > 0 && z[2] > 0) k3++; else k2++;
        if (lg && ++kf % 20000 == 0) rt_log("gpu: %d triangles with depth, %d flat\n", k3, k2);
    }
    return gpu3d_tri(mode == 6 ? 0xffff0000u : gpu_tex & 0xffff0000u, mode == 4 || mode == 6, row, fx, fy, fr, fu, fv);   /* (mode 6: no texture - a blank page) */
}

/* Sutherland-Hodgman on one edge of the frame; attributes a[0..4] = x, y, w,
   u*w, v*w (w = 1/z: linear in screen space, so the clipped corners keep
   perspective-correct texture coordinates) */
static int gclip(double (*in)[5], int n, double (*out)[5], int axis, double lim, int keep_ge)
{
    int m = 0;
    for (int i = 0; i < n; i++) {
        const double *p = in[i], *q = in[(i + 1) % n];
        int pin = keep_ge ? p[axis] >= lim : p[axis] <= lim, qin = keep_ge ? q[axis] >= lim : q[axis] <= lim;
        if (pin) memcpy(out[m++], p, sizeof out[0]);
        if (pin != qin) {
            double t = (lim - p[axis]) / (q[axis] - p[axis]);
            for (int k = 0; k < 5; k++) out[m][k] = p[k] + (q[k] - p[k]) * t;
            out[m][axis] = lim;
            m++;
        }
    }
    return m;
}

/* a polygon (frame pixels, texels, camera depth per corner or NULL) to the
   GPU: clipped to the frame first - Direct3D drops pre-transformed triangles
   whose corners lie far off screen (walls right in front: missing triangles) */
int gpu_capture_poly(const double *x, const double *y, const double *u, const double *v, const double *z, int n)
{
    if (!gpu_on() || !gpu3d_capturing() || !rt_hr_on || !gpu_2d_ok()) return 0;
    int mode = RD8(0x8002d0);
    if (!gpu_mode_ok(mode) || n < 3 || n > 8) return 0;
    int row = gpu_row(mode);
    if (row < 0) return 0;
    int depth = z != NULL;
    for (int i = 0; z && i < n; i++) if (!(z[i] > 0)) depth = 0;
    double A[16][5], B[16][5];
    for (int i = 0; i < n; i++) {
        double w = depth ? 256.0 / z[i] : 1.0;
        A[i][0] = x[i]; A[i][1] = y[i]; A[i][2] = w; A[i][3] = u[i] * w; A[i][4] = v[i] * w;
    }
    double fw = (double)rt_hr_w * rt_hr_n, fh = 240.0 * rt_hr_n;
    int m = gclip(A, n, B, 0, -1.0, 1);
    m = gclip(B, m, A, 0, fw + 1.0, 0);
    m = gclip(A, m, B, 1, -1.0, 1);
    m = gclip(B, m, A, 1, fh + 1.0, 0);
    {   static int k3, k2, kf, lg = -1;
        if (lg < 0) lg = getenv(ENV("GPULOG")) != NULL;
        if (depth) k3++; else k2++;
        if (lg && ++kf % 20000 == 0) rt_log("gpu: %d polygons with depth, %d flat\n", k3, k2);
    }
    if (getenv(ENV("GPUTRI")) && sweep_cur_yaw >= 0 && getenv(ENV("PROBEYAW")) && (int)strtol(getenv(ENV("PROBEYAW")), NULL, 16) == sweep_cur_yaw) {
        {   static u32 pal[256]; pal_mode(mode, pal);
            u32 pg = gpu_tex & 0xffff0000u;
            int tu = (int)u[0] & 255, tv = (int)v[0] & 255, tx = RD8(pg + tv * 256 + tu);
            rt_log("gtri tex %08x row %d uv0 %.1f,%.1f texel %02x -> %08x | 230 %08x 1e0 %08x | ", gpu_tex, row, u[0], v[0], tx, pal[tx], RD32(0x800230), RD32(0x8001e0)); }
        rt_log("gtri mode %d n %d ->%d:", mode, n, m);
        for (int i = 0; i < n; i++) rt_log(" (%.0f,%.0f z%.0f)", x[i], y[i], z ? z[i] : -1);
        rt_log("\n");
    }
    if (m < 3) return 1;   /* off screen: nothing to draw (and nothing for the software path) */
    u32 page = mode == 6 ? 0xffff0000u : gpu_tex & 0xffff0000u;
    int blend = mode == 4 || mode == 6;
    for (int i = 1; i + 1 < m; i++) {
        int k[3] = {0, i, i + 1};
        float fx[3], fy[3], fr[3], fu[3], fv[3];
        for (int j = 0; j < 3; j++) {
            const double *p = A[k[j]];
            fx[j] = (float)p[0]; fy[j] = (float)p[1]; fr[j] = (float)p[2];
            fu[j] = (float)(p[3] / p[2]); fv[j] = (float)(p[4] / p[2]);
        }
        gpu3d_tri(page, blend, row, fx, fy, fr, fu, fv);
    }
    return 1;
}
