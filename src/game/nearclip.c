/* Near-plane clipping for the world polygons.
 *
 * The game projects each corner as x = X*H/Z + OFX, y = Y*H/Z + OFY and drops
 * a polygon only when ALL its corners are nearer than 20h.  A polygon with a
 * corner behind the camera gets that corner thrown across the screen (or
 * mirrored): a piece of wall missing or a wrong triangle over the view, and
 * quads whose facing test (448490: the projected corners' winding) flips are
 * dropped - a platform right in front vanished.  The original does this too;
 * the wide view shows more of it.
 *
 * Here:
 *   - every projector records, per frame, screen point -> camera-space point
 *     (448128 / 448490 / 448924 / 448ba4 wrapped, the batch projector 44ea74
 *     through tools/subst_trilogy.txt 44ebde);
 *   - a corner behind the near plane gets a usable screen point in the packet
 *     (where its edge to a visible corner crosses the near plane), so the
 *     builders' screen culls keep the polygon; the quad facing test is done
 *     in camera space for such quads;
 *   - 4473d0 (packet points -> view) looks the triangle's corners up; if one
 *     is behind the near plane, the rasterizer call (44b934) draws the
 *     triangle clipped at the near plane instead (texture coordinates
 *     interpolated), through the sliced path of hires.c.
 * AT_NONEAR=1 turns it off (tests). */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <SDL2/SDL.h>
#include "rt.h"

#define RET(n) (cpu.r[R_ESP] += 4 + (n))
extern void (*rt_wrap_orig(const char *native, u32 *addr))(void);

#define NEAR 4      /* clip plane: the game drops a face only when all its corners are nearer than 20h - pieces of a
                       wall touching the camera are nearer than that and still on screen */
#define TAB 16384

typedef struct { u32 key, gen; s32 X, Y, Z; s16 ofx, ofy; s32 h; int amb; u32 seq; } Ent;   /* amb: another point has this screen key; seq: order recorded */
static u32 seqc;
static Ent tab[TAB];
static u32 gen = 1;
static int off = -1;

/* hires.c: a three-point packet (4498dc / 449dd0 - the cryo pods' dark glass
   lids, 50% blend) is being drawn - it keeps the game's own near handling: a
   lid crossing the camera is not drawn clipped (that spread the dark glass
   over the whole view when the player walked into a pod).  The near rescue is
   for the map's walls (pieces touching the camera). */
int nc_obj;

static int nc_off(void)
{
    if (off < 0) off = getenv(ENV("NONEAR")) != NULL;
    return off;
}

void nearclip_new_frame(void) { gen++; }

static u32 hkey(u32 k) { k ^= k >> 16; k *= 0x45d9f3bu; k ^= k >> 16; return k & (TAB - 1); }

static void rec(s16 x, s16 y, s32 X, s32 Y, s32 Z, s16 ofx, s16 ofy, s32 h)
{
    u32 key = (u16)x | (u32)(u16)y << 16;
    for (u32 i = hkey(key), n = 0; n < 64; i = (i + 1) & (TAB - 1), n++) {
        Ent *e = &tab[i];
        if (e->gen == gen && e->key == key) {
            if (e->X == X && e->Y == Y && e->Z == Z) return;
            e->amb = 1;   /* a different point on the same pixel: kept too (each corner picks its own) */
            continue;
        }
        if (e->gen != gen) {
            e->key = key; e->gen = gen; e->X = X; e->Y = Y; e->Z = Z; e->ofx = ofx; e->ofy = ofy; e->h = h; e->amb = 0; e->seq = ++seqc;
            return;
        }
    }
}

/* every point recorded at this screen pixel (several: different points that
   project to the same pixel - an object's corner over a wall's) */
static int find_all(s32 x, s32 y, const Ent **out, int max)
{
    u32 key = (u16)x | (u32)(u16)y << 16;
    int k = 0;
    for (u32 i = hkey(key), n = 0; n < 64 && k < max; i = (i + 1) & (TAB - 1), n++) {
        const Ent *e = &tab[i];
        if (e->gen != gen) break;
        if (e->key == key) out[k++] = e;
    }
    return k;
}

/* a packet's corners with several candidates: the one on the plane of three
   sure corners (1/Z is linear in screen x, y on a plane), else the one recorded
   closest in order to the others (one projector call records a face's corners
   together).  Without this the corner had no depth: the GPU renderer drew that
   triangle flat, its neighbour in perspective - half a face shifted */
static void pick_corners(int n, const Ent *c[4][4], const int *nc, const s32 *sx, const s32 *sy, const Ent **e)
{
    int sure[4], ns = 0;
    for (int i = 0; i < n; i++) { e[i] = c[i][0]; if (nc[i] == 1) sure[ns++] = i; }
    if (ns == n) return;
    if (ns >= 3 && c[sure[0]][0]->Z > 0 && c[sure[1]][0]->Z > 0 && c[sure[2]][0]->Z > 0) {
        int a = sure[0], b = sure[1], d = sure[2];
        double x1 = sx[b] - sx[a], y1 = sy[b] - sy[a], x2 = sx[d] - sx[a], y2 = sy[d] - sy[a];
        double det = x1 * y2 - x2 * y1;
        if (det != 0) {
            double w0 = 1.0 / c[a][0]->Z, w1 = 1.0 / c[b][0]->Z - w0, w2 = 1.0 / c[d][0]->Z - w0;
            double ga = (w1 * y2 - w2 * y1) / det, gb = (x1 * w2 - x2 * w1) / det;
            for (int i = 0; i < n; i++) {
                if (nc[i] == 1) continue;
                double pw = w0 + ga * (sx[i] - sx[a]) + gb * (sy[i] - sy[a]), best = 1e30;
                for (int j = 0; j < nc[i]; j++) {
                    double dd = c[i][j]->Z > 0 ? fabs(1.0 / c[i][j]->Z - pw) : 1e20;
                    if (dd < best) { best = dd; e[i] = c[i][j]; }
                }
            }
            return;
        }
    }
    /* by recording order: the combination with the smallest spread */
    u32 best = 0xffffffffu;
    int idx[4] = {0, 0, 0, 0};
    for (;;) {
        u32 lo = 0xffffffffu, hi = 0;
        for (int i = 0; i < n; i++) { u32 q = c[i][idx[i]]->seq; if (q < lo) lo = q; if (q > hi) hi = q; }
        if (hi - lo < best) { best = hi - lo; for (int i = 0; i < n; i++) e[i] = c[i][idx[i]]; }
        int i = 0;
        while (i < n && ++idx[i] >= nc[i]) idx[i++] = 0;
        if (i == n) break;
    }
}

/* the projectors' own arithmetic: 32-bit product, truncating divide, z 0 -> -1 */
static s16 proj(s32 v, s32 z, s32 h, s16 o)
{
    s32 zz = z ? z : -1;
    s32 p = (s32)((u32)v * (u32)h);
    return (s16)(p / zz + o);
}

/* camera-space corners of the last projection: 64ba00, 64b9f0, 64b9e0, 64b9d0 */
static void corner(int i, s32 *X, s32 *Y, s32 *Z)
{
    u32 a = 0x64ba00 - 0x10 * (u32)i;
    *X = (s32)RD32(a); *Y = (s32)RD32(a + 4); *Z = (s32)RD32(a + 8);
}

/* after a polygon projector: record the corners; corners behind the near plane
   get a usable point in the packet.  Returns 1 when the polygon crosses the
   near plane. */
static int after_poly(int n, u32 pk)
{
    s32 X[4], Y[4], Z[4];
    int behind = 0;
    for (int i = 0; i < n; i++) { corner(i, &X[i], &Y[i], &Z[i]); behind += Z[i] < NEAR; }
    if (behind == n) return 0;
    if (behind && getenv(ENV("NCHLOG"))) {   /* AT_NCHLOG: the packets crossing the near plane (handler +4, flags +8) */
        static int k;
        extern u32 rt_cur_face_type;
        if (k++ < 300) rt_log("nch pk %08x h %08x +8 %08x n %d behind %d type %u\n", pk, RD32(pk + 4), RD32(pk + 8), n, behind, rt_cur_face_type);
    }
    if (nc_obj && behind) {   /* object face across the near plane: as the game (no usable points; dropped or rejected) */
        s32 h = (s32)RD32(0x800168);
        s16 ofx = (s16)RD16(0x4ad614), ofy = (s16)RD16(0x4ad616);
        for (int i = 0; i < n; i++) rec(proj(X[i], Z[i], h, ofx), proj(Y[i], Z[i], h, ofy), X[i], Y[i], Z[i], ofx, ofy, h);
        return 0;
    }
    s32 h = (s32)RD32(0x800168);
    s16 ofx = (s16)RD16(0x4ad614), ofy = (s16)RD16(0x4ad616);
    for (int i = 0; i < n; i++) {
        s16 x = proj(X[i], Z[i], h, ofx), y = proj(Y[i], Z[i], h, ofy);
        if (Z[i] < NEAR) {
            /* the point where an edge to a visible corner crosses the near plane */
            int j = -1;
            for (int d = 1; d < n && j < 0; d++) { int k = (i + d) % n; if (Z[k] >= NEAR) j = k; }
            double t = (double)(NEAR - Z[i]) / (double)(Z[j] - Z[i]);
            double px = X[i] + (X[j] - X[i]) * t, py = Y[i] + (Y[j] - Y[i]) * t;
            double sx = px * h / NEAR + ofx, sy = py * h / NEAR + ofy;
            if (sx > 32000) sx = 32000; if (sx < -32000) sx = -32000;
            if (sy > 32000) sy = 32000; if (sy < -32000) sy = -32000;
            s16 nx = (s16)lround(sx), ny = (s16)lround(sy);
            int hit = 0;
            for (u32 o = 0x0c; o <= 0x24; o += 8)
                if ((s16)RD16(pk + o) == x && (s16)RD16(pk + o + 2) == y) { WR16(pk + o, (u16)nx); WR16(pk + o + 2, (u16)ny); hit++; }
            if (getenv(ENV("NCLOG"))) {
                static int k;
                if (k++ < 40) rt_log("nearclip: proj n %d pk %08x corner %d z %d -> %d,%d (game %d,%d) slots %d,%d %d,%d %d,%d %d,%d hit %d\n", n, pk, i, Z[i],
                                     nx, ny, x, y, (s16)RD16(pk + 0xc), (s16)RD16(pk + 0xe), (s16)RD16(pk + 0x14), (s16)RD16(pk + 0x16),
                                     (s16)RD16(pk + 0x1c), (s16)RD16(pk + 0x1e), (s16)RD16(pk + 0x24), (s16)RD16(pk + 0x26), hit);
            }
            x = nx; y = ny;
        }
        rec(x, y, X[i], Y[i], Z[i], ofx, ofy, h);
    }
    return behind > 0;
}

/* 448128: triangle (facing test done in camera space already) */
void N_proj_tri(void)
{
    u32 pk = RD32(0x63e2e0);
    rt_wrap_orig("N_proj_tri", NULL)();
    if (!nc_off()) { u32 r[8]; memcpy(r, cpu.r, sizeof r); after_poly(3, pk); memcpy(cpu.r, r, sizeof r); }
}

/* 448924: triangle, no facing test */
void N_proj_tri2(void)
{
    u32 pk = RD32(0x63e2e0);
    rt_wrap_orig("N_proj_tri2", NULL)();
    if (!nc_off()) { u32 r[8]; memcpy(r, cpu.r, sizeof r); after_poly(3, pk); memcpy(cpu.r, r, sizeof r); }
}

/* 448ba4: quad (object), no facing test */
void N_proj_quad2(void)
{
    u32 pk = RD32(0x63e2e0);
    rt_wrap_orig("N_proj_quad2", NULL)();
    if (!nc_off()) { u32 r[8]; memcpy(r, cpu.r, sizeof r); after_poly(4, pk); memcpy(cpu.r, r, sizeof r); }
}

/* 448490: quad; returns the projected winding of corners 0-2 (> 0 = facing):
   for a quad across the near plane that sign is garbage - the winding in
   camera space instead (the triple product, same sign for visible quads) */
void N_proj_quad(void)
{
    u32 pk = RD32(0x63e2e0);
    rt_wrap_orig("N_proj_quad", NULL)();
    if (nc_off()) return;
    s32 ret = (s32)cpu.r[R_EAX];
    u32 r[8];
    memcpy(r, cpu.r, sizeof r);
    s32 X[3], Y[3], Z[3];
    for (int i = 0; i < 3; i++) corner(i, &X[i], &Y[i], &Z[i]);
    double tp = (double)X[0] * ((double)Y[1] * Z[2] - (double)Z[1] * Y[2])
              - (double)Y[0] * ((double)X[1] * Z[2] - (double)Z[1] * X[2])
              + (double)Z[0] * ((double)X[1] * Y[2] - (double)Y[1] * X[2]);
    static int calib = -1;
    {   /* AT_NCLOG: does the camera-space winding agree with the game's for visible quads? */
        static int agree, disagree, logged;
        if (getenv(ENV("NCLOG")) && Z[0] >= NEAR && Z[1] >= NEAR && Z[2] >= NEAR && ret != -1 && ret != 0 && tp != 0) {
            if ((ret > 0) == (tp > 0)) agree++; else disagree++;
            if (agree + disagree == 2000 && !logged) { logged = 1; rt_log("nearclip: winding agree %d disagree %d\n", agree, disagree); }
        }
    }
    if (calib < 0) calib = 1;   /* sign: see AT_NCLOG */
    int crosses = after_poly(4, pk);
    memcpy(cpu.r, r, sizeof r);
    if (crosses) cpu.r[R_EAX] = (calib ? tp > 0 : tp < 0) ? 1u : (u32)-1;
}

/* tools/subst_trilogy.txt 44ebde: one point of 44ea74 (the batch projector of
   the subdivided near walls) is done; its screen x,y are the two shorts
   before ecx, its camera-space point still in 64ba00 */
u32 rt_proj_pt(u32 xy)
{
    if (nc_off()) return 0;
    s32 X, Y, Z;
    corner(0, &X, &Y, &Z);
    rec((s16)RD16(xy), (s16)RD16(xy + 2), X, Y, Z, (s16)RD16(0x4ad614), (s16)RD16(0x4ad616), (s32)RD32(0x800168));
    return 0;
}

/* ---- the triangle being drawn ---- */
static struct { int on, nv, amb; s32 sx[4], sy[4]; const Ent *e[4]; } ctx;   /* nv: corners looked up (all found); amb: one was picked among several points */

static int nmiss, namb, nrect, nall, npick;   /* (AT_DEPTHLOG; npick: corners chosen among several points) */

/* 4473d0, before it scales: the triangle's points (800210.., 800220..) */
void nearclip_vp_before(void)
{
    ctx.on = 0; ctx.nv = 0; ctx.amb = 0;
    if (nc_off()) return;
    int behind = 0, n;
    const Ent *cand[4][4];
    int nc[4];
    s32 px[4], py[4];
    for (n = 0; n < 4; n++) {   /* (quads: 4 corners; the GPU renderer wants their depth too) */
        px[n] = (s32)RD32(0x800210 + n * 4); py[n] = (s32)RD32(0x800220 + n * 4);
        nc[n] = find_all(px[n], py[n], cand[n], 4);
        if (!nc[n]) break;
        { static int nopick = -1; if (nopick < 0) nopick = getenv(ENV("NOPICK")) != NULL; if (nopick && nc[n] > 1) break; }   /* AT_NOPICK: the old rule (tests) */
    }
    if (n >= 3) {
        pick_corners(n, cand, nc, px, py, ctx.e);
        for (int i = 0; i < n; i++) { behind += ctx.e[i]->Z < NEAR; if (nc[i] > 1) { npick++; ctx.amb = 1; } }
    }
    if (n < 3) {   /* AT_DEPTHLOG: packets whose corners have no depth (sprites excepted), by reason */
        static int on = -1; static u64 t0;
        if (on < 0) on = getenv(ENV("DEPTHLOG")) != NULL;
        if (on) {
            int rect = (s32)RD32(0x800210) == (s32)RD32(0x800218) && (s32)RD32(0x800220) == (s32)RD32(0x800224);
            if (rect) nrect++;
            else {
                u32 key = (u16)(s32)RD32(0x800210 + n * 4) | (u32)(u16)(s32)RD32(0x800220 + n * 4) << 16;
                int amb = 0;
                for (u32 i = hkey(key), m = 0; m < 64; i = (i + 1) & (TAB - 1), m++)
                    if (tab[i].gen == gen && tab[i].key == key) { amb = 1; break; }
                if (amb) namb++; else nmiss++;
                {   static int k; const char *e2 = getenv(ENV("DEPTHLOG"));
                    if (amb && e2 && atoi(e2) >= 2 && SDL_GetTicks64() > (u64)atoi(e2) && k++ < 40)
                        rt_log("ambiguous: %d,%d %d,%d %d,%d %d,%d (corner %d)\n", (s32)RD32(0x800210), (s32)RD32(0x800220), (s32)RD32(0x800214), (s32)RD32(0x800224),
                               (s32)RD32(0x800218), (s32)RD32(0x800228), (s32)RD32(0x80021c), (s32)RD32(0x80022c), n);
                }
            }
            u64 t = SDL_GetTicks64();
            if (t - t0 > 3000) { rt_log("depth: %d packets ok, %d sprites, %d ambiguous, %d not recorded, %d corners picked\n", nall, nrect, namb, nmiss, npick); t0 = t; nall = nrect = namb = nmiss = npick = 0; }
        }
        return;
    }
    ctx.nv = n;
    { static int on = -1; if (on < 0) on = getenv(ENV("DEPTHLOG")) != NULL; if (on) nall++; }
    /* a picked corner gives the GPU renderer its depth only: a wrong pick here
       redrew a polygon from the wrong 3D points (a dark beam across the view
       from a door) - near clipping and the reject bypass need sure corners */
    if (behind && behind < n && !nc_obj && !ctx.amb) ctx.on = 1;
}

/* ... after it scaled them: the values the rasterizer will see */
void nearclip_vp_after(void)
{
    for (int i = 0; i < ctx.nv; i++) { ctx.sx[i] = (s32)RD32(0x800210 + i * 4); ctx.sy[i] = (s32)RD32(0x800220 + i * 4); }
}

/* 44b934 (from hires.c tri_impl): draw the current triangle clipped at the
   near plane; 0 = not ours.  xs/ys: the rasterizer's points (whole pixels) */
extern void hr_draw_poly(const double *x, const double *y, const double *u, const double *v, const double *z, int n);

int nearclip_nv(void) { return ctx.nv; }

/* (GPU renderer) the camera depth of the corner at this view point of the
   packet being drawn - 0 when it is not a projected 3D point */
double nearclip_depth(double x, double y)
{
    for (int j = 0; j < ctx.nv; j++)
        if (fabs(x - ctx.sx[j]) < 1.5 && fabs(y - ctx.sy[j]) < 1.5) return ctx.e[j]->Z >= NEAR ? ctx.e[j]->Z : 0;
    return 0;
}
int nearclip_tri(const double *xs, const double *ys, const double *us, const double *vs)
{
    if (!ctx.on) return 0;
    ctx.on = 0;
    const Ent *e[3];
    for (int i = 0; i < 3; i++) {
        e[i] = NULL;
        for (int j = 0; j < ctx.nv; j++)
            if (fabs(xs[i] - ctx.sx[j]) < 1.5 && fabs(ys[i] - ctx.sy[j]) < 1.5) { e[i] = ctx.e[j]; break; }
        if (!e[i]) {
            static int k;
            if (getenv(ENV("CULLLOG")) && k++ < 30)
                rt_log("nearclip: no match for corner %d (%.0f,%.0f); packet corners %d,%d %d,%d %d,%d %d,%d (nv %d)\n", i, xs[i], ys[i],
                       ctx.sx[0], ctx.sy[0], ctx.sx[1], ctx.sy[1], ctx.sx[2], ctx.sy[2], ctx.nv > 3 ? ctx.sx[3] : 0, ctx.nv > 3 ? ctx.sy[3] : 0, ctx.nv);
            return 0;
        }
    }
    /* clip at z = NEAR in camera space (x, y, z, u, v linear along the edges) */
    double P[3][5], Q[4][5];
    for (int i = 0; i < 3; i++) { P[i][0] = e[i]->X; P[i][1] = e[i]->Y; P[i][2] = e[i]->Z; P[i][3] = us[i]; P[i][4] = vs[i]; }
    int m = 0;
    for (int i = 0; i < 3; i++) {
        const double *p = P[i], *q = P[(i + 1) % 3];
        int pin = p[2] >= NEAR, qin = q[2] >= NEAR;
        if (pin) memcpy(Q[m++], p, sizeof Q[0]);
        if (pin != qin) {
            double t = (NEAR - p[2]) / (q[2] - p[2]);
            for (int k = 0; k < 5; k++) Q[m][k] = p[k] + (q[k] - p[k]) * t;
            Q[m][2] = NEAR;
            m++;
        }
    }
    if (m < 3) return 1;
    /* project like the game, then to the view like 4473d0 */
    double sxs = 1, sys = 1;
    if (RD16(0x4ad550) != 0 || rt_hr_on) { sxs = (double)(s32)RD32(0x800294) / rt_hr_w; sys = (double)(s32)RD32(0x80029c) / 240.0; }
    double x[4], y[4], u[4], v[4], zz[4];
    for (int i = 0; i < m; i++) {
        zz[i] = Q[i][2];
        x[i] = (Q[i][0] * e[0]->h / Q[i][2] + e[0]->ofx) * sxs;
        y[i] = (Q[i][1] * e[0]->h / Q[i][2] + e[0]->ofy) * sys;
        u[i] = Q[i][3]; v[i] = Q[i][4];
    }
    static int k;
    if (getenv(ENV("NCLOG")) && k++ < 30)
        rt_log("nearclip: tri z %d %d %d -> %d points\n", e[0]->Z, e[1]->Z, e[2]->Z, m);
    hr_draw_poly(x, y, u, v, zz, m);
    return 1;
}

/* (hires.c probe) what the lookup found for the triangle being drawn */
void nearclip_dbg(char *b, int n)
{
    int k = snprintf(b, n, "nc on %d", ctx.on);
    for (int i = 0; i < 3 && k < n; i++) {
        s32 x = (s32)RD32(0x800210 + i * 4) >> 16, y = (s32)RD32(0x800220 + i * 4);
        k += snprintf(b + k, n - k, " | %d,%d", x, y);
    }
}

/* (hires.c AT_CULLLOG) what the lookup knows about the triangle being drawn:
   corners found, how many behind the near plane */
void nearclip_info(int *nv, int *behind)
{
    *nv = ctx.nv; *behind = 0;
    for (int i = 0; i < ctx.nv; i++) *behind += ctx.e[i]->Z < NEAR;
}

/* the triangle being drawn is a real one in front of the camera (all its
   packet corners recorded, every depth > 0) - its projection may still reach
   past both screen edges (a wall touching the camera), which the rasterizer's
   "thrown across the screen" reject must not drop */
int nearclip_all_in_front(void)
{
    if (nc_off() || ctx.nv < 3 || nc_obj || ctx.amb) return 0;   /* (three-point packets, picked corners: the game's own rejects) */
    for (int i = 0; i < ctx.nv; i++) if (ctx.e[i]->Z <= 0) return 0;
    return 1;
}
