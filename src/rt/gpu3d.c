/* GPU renderer for the game's textured triangles (Direct3D 9).
 *
 * The game (src/game) hands over, per frame, the triangles its software
 * rasterizer would have drawn - in its own drawing order - with their
 * 8-bit texture page (a 256x256 block of guest memory) and a 256-colour
 * palette worked out from the game's own colour tables for that triangle
 * (light level, palette, mode).  Here they are drawn at the output
 * resolution: texel -> palette lookup in a pixel shader, perspective-correct
 * where the game supplied a depth (rhw = 1/z), see-through texels by alpha
 * test (palette alpha 0), 50 % blends by alpha blending.  The software frame
 * (everything else: HUD bars, text, lines) goes over it with its empty
 * pixels transparent (video.c).
 *
 * Capture runs in the game's frame pass, drawing in the presenter; a frame's
 * list is published when the game copies the frame to the screen. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d9.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"

#define ROWS 2048                 /* palette rows per frame */
#define MAXV (3 * 60000)
#define NPAGE 64

typedef struct { float x, y, z, rhw, u, v, pu, pv; } Vtx;   /* XYZRHW | TEX2 */
typedef struct { u32 page; int blend, first, count; } Batch;

typedef struct {
    Vtx *v; int nv;
    Batch *b; int nb;
    u32 *pal; int nrows;
    float fw, fh;
    int valid;
} Frame;

static Frame fr[2];             /* [cap] being filled, [!cap] shown */
static int cap;
static int capturing;

static void frame_alloc(Frame *f)
{
    if (!f->v) {
        f->v = malloc(sizeof(Vtx) * MAXV);
        f->b = malloc(sizeof(Batch) * (MAXV / 3));
        f->pal = malloc(sizeof(u32) * 256 * ROWS);
    }
}

void gpu3d_frame_begin(float fw, float fh)
{
    Frame *f = &fr[cap];
    frame_alloc(f);
    f->nv = f->nb = f->nrows = 0;
    f->fw = fw; f->fh = fh;
    f->valid = 0;
    capturing = 1;
}

int gpu3d_capturing(void) { return capturing; }

/* a new palette row for this frame (-1: full) */
int gpu3d_palette(const u32 *argb)
{
    Frame *f = &fr[cap];
    if (!capturing || f->nrows >= ROWS) return -1;
    memcpy(f->pal + (size_t)f->nrows * 256, argb, 256 * sizeof(u32));
    return f->nrows++;
}

/* one triangle: positions in frame pixels, rhw (1 = flat 2D), texels 0..256 */
int gpu3d_tri(u32 page, int blend, int row, const float *x, const float *y, const float *rhw, const float *u, const float *v)
{
    Frame *f = &fr[cap];
    if (!capturing || row < 0 || f->nv + 3 > MAXV) return 0;
    if (!f->nb || f->b[f->nb - 1].page != page || f->b[f->nb - 1].blend != blend) {
        f->b[f->nb].page = page; f->b[f->nb].blend = blend; f->b[f->nb].first = f->nv; f->b[f->nb].count = 0;
        f->nb++;
    }
    float pv = (row + 0.5f) / ROWS;
    for (int i = 0; i < 3; i++) {
        Vtx *o = &f->v[f->nv++];
        static int norhw = -1;
        if (norhw < 0) norhw = getenv(ENV("NORHW")) != NULL;
        o->x = x[i]; o->y = y[i]; o->z = 0.5f; o->rhw = norhw ? 1.0f : rhw[i];
        /* the software spans sample texel floor(u + 0.5): point sampling at (u + 0.5) / 256 */
        o->u = (u[i] + 0.5f) / 256.0f; o->v = (v[i] + 0.5f) / 256.0f;
        o->pu = 0; o->pv = pv;
    }
    f->b[f->nb - 1].count++;
    return 1;
}

void gpu3d_frame_end(void)
{
    if (!capturing) return;
    capturing = 0;
    fr[cap].valid = 1;
    {   /* <ENV>GPULOG=1: the first frames' counts */
        static int k;
        if (getenv(ENV("GPULOG")) && k++ % 50 == 0) rt_log("gpu3d: frame %d tris, %d batches, %d palettes, %.0fx%.0f\n", fr[cap].nv / 3, fr[cap].nb, fr[cap].nrows, fr[cap].fw, fr[cap].fh);
    }
    cap ^= 1;
}

void gpu3d_frame_abort(void) { capturing = 0; fr[0].valid = fr[1].valid = 0; }

int gpu3d_ready(void) { return fr[cap ^ 1].valid; }
int gpu3d_shown_tris(void)
{
    Frame *f = &fr[cap ^ 1];
    if (!f->valid) return -1;
    if (f->nv) {
        const Vtx *v = &f->v[0];
        int row = (int)(v->pv * ROWS), tu = (int)(v->u * 256), tv = (int)(v->v * 256);
        u32 pg = f->b[0].page;
        u8 tx = pg == 0xffff0000u ? 0 : MEM[pg + (tv & 255) * 256 + (tu & 255)];
        for (int i = 0; i < 3; i++) rt_log("  v%d x %.2f y %.2f z %.2f rhw %.4f u %.4f v %.4f pu %.4f pv %.5f\n", i, v[i].x, v[i].y, v[i].z, v[i].rhw, v[i].u, v[i].v, v[i].pu, v[i].pv);
        rt_log("gpu3d shown: %d batches, first page %08x row %d nrows %d texel(%d,%d)=%02x pal %08x\n", f->nb, pg, row, f->nrows, tu, tv, tx, f->pal[row * 256 + tx]);
    }
    for (int b = 0; b < f->nb; b++) {
        const Vtx *q = &f->v[f->b[b].first];
        rt_log("  batch %d page %08x blend %d %d tris; v0 %.0f,%.0f uv %.3f,%.3f pv %.5f\n", b, f->b[b].page, f->b[b].blend, f->b[b].count, q->x, q->y, q->u, q->v, q->pv);
    }
    return f->nv / 3;
}

/* ---- presenter side ---- */
extern void *video_compile(const char *src, const char *profile, SIZE_T *n);

static const char *PS_PAL =
    "sampler2D page : register(s0);\n"
    "sampler2D pal : register(s1);\n"
    "float4 k : register(c0);\n"                 /* x: output alpha */
    "float4 main(float2 uv : TEXCOORD0, float2 pr : TEXCOORD1) : COLOR {\n"
    "  float i = tex2D(page, uv).r;\n"
    "  if (k.y > 1.5) return float4(i, i, i, 1);\n"
    "  if (k.y > 0) return float4(1, 0, 0, 1);\n"
    "  float4 c = tex2D(pal, float2(i * (255.0 / 256.0) + 0.5 / 256.0, pr.y));\n"
    "  clip(c.a - 0.5);\n"
    "  return float4(c.rgb, k.x);\n"
    "}\n";

static IDirect3DPixelShader9 *ps_pal;
static IDirect3DTexture9 *pal_tex;
static IDirect3DDevice9 *cur_dev;
static struct { u32 addr; u32 hash; IDirect3DTexture9 *t; } pages[NPAGE];

static u32 page_hash(const u8 *p)
{
    u32 h = 2166136261u;
    const u32 *q = (const u32 *)p;
    for (int i = 0; i < 65536 / 4; i++) h = (h ^ q[i]) * 16777619u;
    return h;
}

static IDirect3DTexture9 *page_tex(IDirect3DDevice9 *dev, u32 addr, u32 *hash_cache, int *hashed)
{
    int k, free_k = -1;
    for (k = 0; k < NPAGE; k++) { if (pages[k].t && pages[k].addr == addr) break; if (!pages[k].t && free_k < 0) free_k = k; }
    u32 h = *hashed ? *hash_cache : addr == 0xffff0000u ? 1u : page_hash(MEM + addr);
    *hash_cache = h; *hashed = 1;
    static int force = -1;
    if (force < 0) force = getenv(ENV("PAGEFORCE")) != NULL;
    if (k < NPAGE && pages[k].hash == h && !force) return pages[k].t;
    if (k == NPAGE) {
        if (free_k < 0) { free_k = (int)(addr >> 16) % NPAGE; IDirect3DTexture9_Release(pages[free_k].t); pages[free_k].t = NULL; }
        k = free_k;
        if (FAILED(IDirect3DDevice9_CreateTexture(dev, 256, 256, 1, 0, D3DFMT_L8, D3DPOOL_MANAGED, &pages[k].t, NULL))) { pages[k].t = NULL; return NULL; }
        pages[k].addr = addr;
    }
    D3DLOCKED_RECT lr;
    if (SUCCEEDED(IDirect3DTexture9_LockRect(pages[k].t, 0, &lr, NULL, 0))) {
        for (int y = 0; y < 256; y++)
            if (addr == 0xffff0000u) memset((u8 *)lr.pBits + y * lr.Pitch, 0, 256);   /* untextured triangles: a blank page */
            else memcpy((u8 *)lr.pBits + y * lr.Pitch, MEM + addr + y * 256, 256);
        IDirect3DTexture9_UnlockRect(pages[k].t, 0);
    }
    pages[k].hash = h;
    return pages[k].t;
}

/* draw the last published frame into the current render target (dw x dh;
   the frame's rows v0..v1 fill it, as the software picture's) */
static int gpu3d_draw2(IDirect3DDevice9 *dev, UINT dw, UINT dh, float v0, float v1);
static double t_pal, t_page, t_draw;
int gpu3d_draw(IDirect3DDevice9 *dev, UINT dw, UINT dh, float v0, float v1)
{
    LARGE_INTEGER a, b, q;
    QueryPerformanceCounter(&a);
    int r = gpu3d_draw2(dev, dw, dh, v0, v1);
    QueryPerformanceCounter(&b); QueryPerformanceFrequency(&q);
    static double tot; static int n;
    tot += (double)(b.QuadPart - a.QuadPart) * 1000.0 / q.QuadPart;
    if (++n == 50) { if (getenv(ENV("GPULOG"))) rt_log("gpu3d: draw %.2f ms (palettes %.2f, pages %.2f, draws %.2f)\n", tot / n, t_pal / n, t_page / n, t_draw / n); tot = t_pal = t_page = t_draw = 0; n = 0; }
    return r;
}
static int gpu3d_draw2(IDirect3DDevice9 *dev, UINT dw, UINT dh, float v0, float v1)
{
    Frame *f = &fr[cap ^ 1];
    if (!f->valid) return 0;
    {   static int k;
        if (getenv(ENV("GPULOG")) && k++ % 50 == 0) rt_log("gpu3d: draw %d tris into %ux%u (rows %.2f-%.2f)\n", f->nv / 3, dw, dh, v0, v1);
    }
    if (dev != cur_dev) {   /* new device: everything again */
        for (int k = 0; k < NPAGE; k++) if (pages[k].t) { IDirect3DTexture9_Release(pages[k].t); pages[k].t = NULL; }
        if (pal_tex) { IDirect3DTexture9_Release(pal_tex); pal_tex = NULL; }
        if (ps_pal) { IDirect3DPixelShader9_Release(ps_pal); ps_pal = NULL; }
        cur_dev = dev;
    }
    if (!ps_pal) {
        SIZE_T n;
        void *bc = video_compile(PS_PAL, "ps_2_0", &n);
        if (bc) { IDirect3DDevice9_CreatePixelShader(dev, (const DWORD *)bc, &ps_pal); free(bc); }
        if (!ps_pal) return 0;
    }
    if (!pal_tex && FAILED(IDirect3DDevice9_CreateTexture(dev, 256, ROWS, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &pal_tex, NULL))) { pal_tex = NULL; return 0; }
    D3DLOCKED_RECT lr;
    RECT rr = {0, 0, 256, f->nrows ? f->nrows : 1};
    if (f->nrows && SUCCEEDED(IDirect3DTexture9_LockRect(pal_tex, 0, &lr, &rr, 0))) {
        for (int r = 0; r < f->nrows; r++) memcpy((u8 *)lr.pBits + r * lr.Pitch, f->pal + (size_t)r * 256, 1024);
        IDirect3DTexture9_UnlockRect(pal_tex, 0);
    }
    /* frame pixels -> render target pixels (D3D9: pixel centres at integers) */
    float sx = dw / f->fw, sy = dh / (f->fh * (v1 - v0)), oy = v0 * f->fh;
    static Vtx *tmp;
    static int ntmp;
    if (ntmp < f->nv) { free(tmp); tmp = malloc(sizeof(Vtx) * f->nv); ntmp = f->nv; }
    for (int i = 0; i < f->nv; i++) {
        tmp[i] = f->v[i];
        tmp[i].x = f->v[i].x * sx - 0.5f;
        tmp[i].y = (f->v[i].y - oy) * sy - 0.5f;
    }
    IDirect3DDevice9_SetVertexShader(dev, NULL);
    IDirect3DDevice9_SetFVF(dev, D3DFVF_XYZRHW | D3DFVF_TEX2);
    IDirect3DDevice9_SetPixelShader(dev, ps_pal);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_ZENABLE, FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_LIGHTING, FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_ALPHATESTENABLE, FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    for (int s = 0; s < 2; s++) {
        IDirect3DDevice9_SetSamplerState(dev, s, D3DSAMP_MINFILTER, D3DTEXF_POINT);
        IDirect3DDevice9_SetSamplerState(dev, s, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
        IDirect3DDevice9_SetSamplerState(dev, s, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
        IDirect3DDevice9_SetSamplerState(dev, s, D3DSAMP_ADDRESSU, s ? D3DTADDRESS_CLAMP : D3DTADDRESS_WRAP);
        IDirect3DDevice9_SetSamplerState(dev, s, D3DSAMP_ADDRESSV, s ? D3DTADDRESS_CLAMP : D3DTADDRESS_WRAP);
    }
    IDirect3DDevice9_SetTexture(dev, 1, (IDirect3DBaseTexture9 *)pal_tex);
    static u32 hcache[NPAGE * 4], haddr[NPAGE * 4];
    static int nh;
    nh = 0;
    for (int b = 0; b < f->nb; b++) {
        const Batch *bt = &f->b[b];
        int hk, hashed = 0;
        for (hk = 0; hk < nh; hk++) if (haddr[hk] == bt->page) { hashed = 1; break; }
        if (hk == nh && nh < NPAGE * 4) { haddr[nh] = bt->page; nh++; }
        IDirect3DTexture9 *t = page_tex(dev, bt->page, &hcache[hk < NPAGE * 4 ? hk : 0], &hashed);
        if (!t) continue;
        IDirect3DDevice9_SetTexture(dev, 0, (IDirect3DBaseTexture9 *)t);
        static int dbg = -1;
        if (dbg < 0) dbg = getenv(ENV("GPUDBG")) ? atoi(getenv(ENV("GPUDBG"))) : 0;
        float k[4] = {bt->blend ? 0.5f : 1.0f, (float)dbg, 0, 0};
        IDirect3DDevice9_SetPixelShaderConstantF(dev, 0, k, 1);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_ALPHABLENDENABLE, bt->blend ? TRUE : FALSE);
        HRESULT hr = IDirect3DDevice9_DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, bt->count, tmp + bt->first, sizeof(Vtx));
        {   static int kk;
            if (getenv(ENV("GPULOG")) && kk++ < 4) rt_log("gpu3d: batch page %08x %d tris -> %08lx, v0 %.1f,%.1f rhw %.3f uv %.3f,%.3f pv %.4f\n", bt->page, bt->count, (unsigned long)hr,
                                                          tmp[bt->first].x, tmp[bt->first].y, tmp[bt->first].rhw, tmp[bt->first].u, tmp[bt->first].v, tmp[bt->first].pv);
        }
    }
    IDirect3DDevice9_SetRenderState(dev, D3DRS_ALPHABLENDENABLE, FALSE);
    IDirect3DDevice9_SetTexture(dev, 0, NULL);
    IDirect3DDevice9_SetTexture(dev, 1, NULL);
    IDirect3DDevice9_SetPixelShader(dev, NULL);
    return 1;
}
