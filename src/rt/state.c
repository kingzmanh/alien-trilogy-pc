/* Save states (tests and bug hunting): the whole running game to a file and back.
 *
 * What a state holds: the CPU (registers, flags, FPU), every 4 KB page of the
 * committed guest memory that is not all zero, and the runtime's own tables
 * that the game's memory refers to (DPMI selectors / blocks / heap, interrupt
 * vectors and timer rate, DOS drive / directories / DTA, the 4 MB frame
 * buffer and its bank, the sound module's sample and sequence slots).  Render scratch memory above the committed
 * range is rebuilt every frame and is not saved.
 *
 * When: the game asks for nothing - state_frame() is called by the game's
 * frame hook at a fixed point (src/game: after a frame is drawn, in play).
 * Save and load happen there, so the host call stack is the same at both
 * ends; the state also records the guest return address of that hook and a
 * load is done only at the same one.  (After loading, the level plays on;
 * leaving the level returns through the host stack of the session that
 * loaded it - fine for testing, not a save game.)
 *
 * Keys: F11 save, F12 load (quick.sav in <root>\states); the Input menu has
 * both.  <ENV>STATE=<file>: load that state at the first possible frame
 * (tests).  <ENV>STATESAVE=<ms>: save quick.sav once, that long after start. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <SDL2/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"

#define STATE_MAGIC 0x32535441u   /* "ATS2" */
#define PAGE 4096u

extern void dpmi_state_io(FILE *f, int save);
extern void irq_state_io(FILE *f, int save);
extern void dos_state_io(FILE *f, int save);
extern void video_state_io(FILE *f, int save);
extern void sound_state_io(FILE *f, int save) __attribute__((weak));
extern void game_state_io(FILE *f, int save) __attribute__((weak));

static int pending;            /* 1 save, 2 load (keys / menu) */
static char pending_path[600];

void state_request(int what) { pending = what; pending_path[0] = 0; }

static void default_path(char *out, int n)
{
    snprintf(out, n, "%s\\states", rt_root);
    CreateDirectoryA(out, NULL);
    snprintf(out, n, "%s\\states\\quick.sav", rt_root);
}

void st_io(FILE *f, int save, void *p, size_t n)
{
    if (save) fwrite(p, 1, n, f);
    else if (fread(p, 1, n, f) != n) rt_log("state: short read\n");
}

static int do_save(const char *path, u32 site)
{
    FILE *f = fopen(path, "wb");
    if (!f) { rt_log("state: cannot write %s\n", path); return 0; }
    u32 hdr[4] = {STATE_MAGIC, site, GUEST_COMMIT, (u32)sizeof cpu};
    fwrite(hdr, 4, 4, f);
    fwrite(&cpu, sizeof cpu, 1, f);
    u32 pages = 0;
    for (u32 a = 0; a < GUEST_COMMIT; a += PAGE) {
        const u64 *q = (const u64 *)(MEM + a);
        int z = 1;
        for (u32 i = 0; i < PAGE / 8; i++) if (q[i]) { z = 0; break; }
        if (z) continue;
        fwrite(&a, 4, 1, f);
        fwrite(MEM + a, 1, PAGE, f);
        pages++;
    }
    u32 end = 0xffffffffu;
    fwrite(&end, 4, 1, f);
    dpmi_state_io(f, 1);
    irq_state_io(f, 1);
    dos_state_io(f, 1);
    video_state_io(f, 1);
    u32 has = sound_state_io != NULL;
    fwrite(&has, 4, 1, f);
    if (has) sound_state_io(f, 1);
    has = game_state_io != NULL;
    fwrite(&has, 4, 1, f);
    if (has) game_state_io(f, 1);
    fclose(f);
    rt_log("state: saved %s (%u pages, site %08x)\n", path, pages, site);
    return 1;
}

static int do_load(const char *path, u32 site)
{
    FILE *f = fopen(path, "rb");
    if (!f) { rt_log("state: cannot read %s\n", path); return 0; }
    u32 hdr[4];
    if (fread(hdr, 4, 4, f) != 4 || hdr[0] != STATE_MAGIC || hdr[2] != GUEST_COMMIT || hdr[3] != sizeof cpu) {
        rt_log("state: %s is not a state of this build\n", path); fclose(f); return 0;
    }
    if (hdr[1] != site) { fclose(f); return -1; }   /* not at the same frame hook: later */
    fread(&cpu, sizeof cpu, 1, f);
    memset(MEM, 0, GUEST_COMMIT);
    u32 a, pages = 0;
    while (fread(&a, 4, 1, f) == 1 && a != 0xffffffffu) {
        if (a >= GUEST_COMMIT || fread(MEM + a, 1, PAGE, f) != PAGE) { rt_log("state: bad page %08x\n", a); break; }
        pages++;
    }
    dpmi_state_io(f, 0);
    irq_state_io(f, 0);
    dos_state_io(f, 0);
    video_state_io(f, 0);
    u32 has = 0;
    fread(&has, 4, 1, f);
    if (has && sound_state_io) sound_state_io(f, 0);
    has = 0;
    if (fread(&has, 4, 1, f) == 1 && has && game_state_io) game_state_io(f, 0);
    fclose(f);
    rt_log("state: loaded %s (%u pages)\n", path, pages);
    return 1;
}

/* the game's frame hook, at its safe point; site = the hook's guest return
   address (which of the game's frame calls this is) */
void state_frame(u32 site)
{
    static int env_done;
    if (!env_done) {
        const char *e = getenv(ENV("STATE"));
        if (e && *e) {
            int r = do_load(e, site);
            if (r != -1) env_done = 1;
            if (r == 1) return;
        } else env_done = 1;
    }
    {
        static int at = -1;
        if (at < 0) { const char *e = getenv(ENV("STATESAVE")); at = e ? atoi(e) : 0; }
        if (at > 0 && SDL_GetTicks64() >= (u64)at) { at = 0; pending = 1; }
    }
    if (!pending) return;
    char path[600];
    if (pending_path[0]) snprintf(path, sizeof path, "%s", pending_path); else default_path(path, sizeof path);
    if (pending == 1) do_save(path, site);
    else if (do_load(path, site) == -1) { rt_log("state: saved at another point of the game (play a level to load it)\n"); }
    pending = 0;
}
