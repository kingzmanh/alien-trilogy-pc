/* PC-side options: <game>_pc.ini next to <game>.exe (created with defaults
 * on first run).  These only change how the PC presents the game. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include "rt.h"

int opt_fullscreen = 1;      /* start in fullscreen (Alt+Enter toggles, remembered) */
int opt_filter = 4;          /* upscale: 0 nearest, 1 bilinear, 2 bicubic, 3 sharp bilinear, 4 xBR */
int opt_sharpen = 1;         /* contrast-adaptive sharpening: 0 off, 1 low, 2 medium, 3 high */
int opt_fxaa = 0;            /* FXAA on the game's picture before upscaling */
int opt_aspect = 0;          /* 0 4:3, 1 stretch, 2 whole multiples of the game's pixels */
int opt_vsync = 1;
int opt_scale = 4;           /* internal resolution of the live 3D (x the game's own resolution) */
int opt_showfps = 0;
int opt_mouse_sens = 100;     /* % of the Windows mouse counts given to the game */
int opt_mouse_invert = 0;
int opt_widescreen = 1;       /* 0 off, 1 zoom to the picture (no cutting), 2 fill the width (cuts top/bottom) */
int opt_hdtext = 1;          /* the game's text redrawn with a smooth font */
int opt_fps_cap = 0;         /* frame limit (View menu, FrameLimit; used by frame-copy natives like libs/modex) */

static char ini_path[700];

static const char default_ini[] =
    "; " GAME_TITLE " - PC options\r\n"
    "\r\n"
    "[video]\r\n"
    "; 1 = start in fullscreen, 0 = in a window (Alt+Enter switches and is remembered)\r\n"
    "Fullscreen=1\r\n"
    "; How the game's own picture is brought up to your screen:\r\n"
    "; Filter: 4 xBR (smooth edges, sharp), 0 nearest (blocky), 1 bilinear (soft), 2 bicubic (smooth), 3 sharp bilinear\r\n"
    "Filter=4\r\n"
    "; Sharpen: contrast-adaptive sharpening after upscaling, 0 off, 1 low, 2 medium, 3 high\r\n"
    "Sharpen=3\r\n"
    "; FXAA: smooth jagged edges of the game's picture before upscaling, 0/1\r\n"
    "FXAA=0\r\n"
    "; Aspect: 0 4:3 like the original monitors, 1 stretch to the screen, 2 whole multiples (square pixels)\r\n"
    "Aspect=0\r\n"
    "; RenderScale: the software 3D (GPU renderer off) and the HUD at this multiple of the game's resolution (1 = original, up to 6)\r\n"
    "RenderScale=1\r\n"
    "; Widescreen: 0 off, 1 zoom to the picture (removes black bars, never cuts or stretches),\r\n"
    ";             2 fill the screen (cuts some of the top and bottom, follows the action)\r\n"
    "Widescreen=2\r\n"
#if HAVE_HDTEXT
    "; HDText: 1 = the game's text redrawn in a smooth font at screen resolution\r\n"
    "HDText=1\r\n"
#endif
    "ShowFPS=0\r\n"
    "SettingsVersion=2\r\n";

static int ini_int(const char *sec, const char *key, int def, int lo, int hi)
{
    int v = GetPrivateProfileIntA(sec, key, def, ini_path);
    return v < lo ? lo : v > hi ? hi : v;
}

/* game-specific options ([game] section etc.) for src/game code */
int settings_int(const char *sec, const char *key, int def, int lo, int hi) { return ini_int(sec, key, def, lo, hi); }

void settings_set_int(const char *sec, const char *key, int v)
{
    char t[16];
    snprintf(t, sizeof t, "%d", v);
    WritePrivateProfileStringA(sec, key, t, ini_path);
}

/* text options (an address, a name...) */
void settings_str(const char *sec, const char *key, const char *def, char *out, int n)
{
    GetPrivateProfileStringA(sec, key, def, out, (DWORD)n, ini_path);
}

void settings_set_str(const char *sec, const char *key, const char *v)
{
    WritePrivateProfileStringA(sec, key, v, ini_path);
}

void settings_load(const char *exe_dir)
{
    snprintf(ini_path, sizeof ini_path, "%s\\" GAME_SHORT "_pc.ini", exe_dir);
    {   /* <ENV>INI=path: a separate settings file (test runs leave the player's own alone) */
        const char *e = getenv(ENV("INI"));
        if (e && *e) snprintf(ini_path, sizeof ini_path, "%s", e);
    }
    if (GetFileAttributesA(ini_path) == INVALID_FILE_ATTRIBUTES) {
        FILE *f = fopen(ini_path, "wb");
        if (f) {
            /* the game's own options (src/game: [game] section, best quality on) */
            extern const char *game_default_ini(void) __attribute__((weak));
            fwrite(default_ini, 1, sizeof default_ini - 1, f);
            if (game_default_ini) fputs(game_default_ini(), f);
            fclose(f);
        }
    }
    opt_fullscreen = ini_int("video", "Fullscreen", 1, 0, 1);
    opt_filter = ini_int("video", "Filter", 4, 0, 4);
    opt_sharpen = ini_int("video", "Sharpen", 3, 0, 3);
    opt_fxaa = ini_int("video", "FXAA", 0, 0, 1);
    opt_aspect = ini_int("video", "Aspect", 0, 0, 2);
    opt_vsync = ini_int("video", "VSync", 1, 0, 1);
    opt_scale = ini_int("video", "RenderScale", 1, 1, 6);
    opt_showfps = ini_int("video", "ShowFPS", 0, 0, 1);
    opt_fps_cap = ini_int("video", "FrameLimit", 0, 0, 200);
    opt_widescreen = ini_int("video", "Widescreen", 2, 0, 2);
    opt_hdtext = ini_int("video", "HDText", 1, 0, 1);
    if (ini_int("video", "SettingsVersion", 1, 0, 99) < 2) {
        /* v2: xBR became the upscaler; FXAA before it only smears the edges
           xBR needs, and strong sharpening adds halos */
        opt_filter = 4; opt_sharpen = 1; opt_fxaa = 0;
        WritePrivateProfileStringA("video", "Filter", "4", ini_path);
        WritePrivateProfileStringA("video", "Sharpen", "1", ini_path);
        WritePrivateProfileStringA("video", "FXAA", "0", ini_path);
        WritePrivateProfileStringA("video", "SettingsVersion", "2", ini_path);
    }
    opt_mouse_sens = ini_int("input", "MouseSensitivity", 100, 10, 800);
    opt_mouse_invert = ini_int("input", "InvertMouseY", 0, 0, 1);
    rt_log("options: Fullscreen=%d Filter=%d Sharpen=%d FXAA=%d Aspect=%d VSync=%d\n",
           opt_fullscreen, opt_filter, opt_sharpen, opt_fxaa, opt_aspect, opt_vsync);
}

static void put(const char *key, int v)
{
    char s[16];
    snprintf(s, sizeof s, "%d", v);
    WritePrivateProfileStringA("video", key, s, ini_path);
}

void settings_save_fullscreen(void) { put("Fullscreen", opt_fullscreen); }

void settings_save_video(void)
{
    put("Filter", opt_filter);
    put("Sharpen", opt_sharpen);
    put("FXAA", opt_fxaa);
    put("Aspect", opt_aspect);
    put("RenderScale", opt_scale);
    put("ShowFPS", opt_showfps);
    put("FrameLimit", opt_fps_cap);
    put("Widescreen", opt_widescreen);
    put("HDText", opt_hdtext);
    {
        char v[16];
        snprintf(v, sizeof v, "%d", opt_mouse_sens);
        WritePrivateProfileStringA("input", "MouseSensitivity", v, ini_path);
        WritePrivateProfileStringA("input", "InvertMouseY", opt_mouse_invert ? "1" : "0", ini_path);
    }
}
