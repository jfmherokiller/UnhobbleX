// par_overlay_gfx.c - the in-game half of the overlay: configuration, the card refresh on the loader's background thread, and the Direct3D 9 drawing from
// the Present hook in par_fps.c.  The pixels come from the portable core (par_overlay.c).  Design notes and limits: docs/OVERLAY.md.
//
// How the card gets onto the screen (Direct3D 9): the background thread renders the card into system memory a few times a second.  On the game's render
// thread, right before the real Present, we copy a changed card into a D3DPOOL_MANAGED texture (the runtime keeps managed textures across device resets, so
// exclusive fullscreen and alt-tab work without hooking Reset) and draw one pre-transformed textured quad.  Everything we touch is saved in a state block
// and restored afterwards; the render target is handled by hand (state blocks do not cover it).  What a frame holds is kept in one place (FrameCtx) so that
// a fault in the middle can still put the device back and release it.  Any failure switches the overlay off, never the game.
//
// Two ways to save the game's state (option states=all|min).  "all" (default, the one tested first): CreateStateBlock(D3DSBT_ALL) + Capture, the pattern of
// Dear ImGui's backend; it copies the whole device state twice and re-applies all of it, about 0.2-0.3 ms per frame on a Ryzen 7 3700X in a trivial scene.
// "min" (experimental): a block that records only the states the card changes: set_card_states() runs once between BeginStateBlock/EndStateBlock (recorded,
// not applied) and once for real, so the saved list and the changed list are the same list by construction.  The recording is a mode of the whole device:
// a game that calls state methods from a second thread during those ~50 calls would have them recorded instead of applied (rare, and why this is optional).
#include "par_ctl.h"
#include "par_overlay.h"
#include "par_overlay_gfx.h"
#include "par_load.h"
#include "par_overlay_state.h"
#include "par_shortcuts.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#define COBJMACROS
#define CINTERFACE
#include <d3d9.h>

extern void logf_(const char* fmt, ...);

C_ASSERT(sizeof(OvlFrame) == sizeof(ParFrame));
C_ASSERT(offsetof(OvlFrame, ms) == offsetof(ParFrame, ms));
C_ASSERT(offsetof(OvlFrame, t_ms) == offsetof(ParFrame, t_ms));
C_ASSERT(offsetof(OvlFrame, flags) == offsetof(ParFrame, flags));
C_ASSERT(OVL_KEY_PREV == PK_PREV && OVL_KEY_DETAILS == PK_DETAILS && OVL_KEY_TOGGLE == PK_TOGGLE && OVL_KEY_MOVE == PK_POSITION && OVL_KEY_RISE == PK_RISE && OVL_KEY_CANCEL == PK_CANCEL && OVL_KEY_RIGHT == PK_RIGHT && OVL_KEY_COUNT == PK_COUNT);
C_ASSERT(OVL_GAME_METRO == PC_GAME_METRO && OVL_GAME_BL2 == PC_GAME_BL2 && OVL_GAME_ARKHAM == PC_GAME_ARKHAM && OVL_GAME_MIRRORS == PC_GAME_MIRRORS && OVL_GAME_CRYO == PC_GAME_CRYO && OVL_GAME_MAFIA == PC_GAME_MAFIA && OVL_GAME_ARKHAM_CITY == PC_GAME_ARKHAM_CITY && OVL_GAME_CM2 == PC_GAME_CM2);

// ================================================================================================ configuration
#define MAX_FAILS 30                             // Direct3D failures without a successful draw in between before the overlay gives up
static int g_cfg_x, g_cfg_y;                     // where par_overlay.txt / PXPAR_OVERLAY put the card (permille of the room, default top-left); the live position is ParCtl.overlay_pos, see ovs_pos
static float g_user_scale = 1.0f;
static unsigned g_interval_ms = 250;
static int g_states_min;                         // option states=min: save only the states the card changes (experimental)
static volatile LONG g_bb_w = 1920, g_bb_h = 1080;   // size of the game's back buffer, published by the render thread
static volatile LONG g_bb_known;                 // the render thread has published a real back buffer size: cards are rendered at the right scale from the start
static int g_popup_auto = 1;                     // option popup=off clears it: no popup on a mode change (it then never opens)
static unsigned g_popup_hold = OVL_POPUP_HOLD_MS;

// Applies the options in `text` (parsed by ovl_parse_config in par_overlay.c).  `implied` is the mode when the text names none: simple for par_overlay.txt (the file
// being there switches the overlay on, so an empty file means "simple"), -1 for the environment variable (options only: the mode stays as the file set it).
static const char* g_cfg_origin = "";
static void cfg_note(const char* msg) { logf_("par/overlay: %s: %s", g_cfg_origin, msg); }

static void apply_config(const char* text, const char* origin, int implied)
{
    OvlConfig c; c.mode = implied; c.pos = -1; c.pos_x = c.pos_y = -1; c.scale = 0.0f; c.interval_ms = 0; c.full = 0; c.states = 0; c.popup_ms = -1;
    g_cfg_origin = origin;
    ovl_parse_config(text, &c, cfg_note);
    if (c.pos_x >= 0) g_cfg_x = c.pos_x;                                 // (x= alone keeps the y that the file or default has, and the other way round)
    if (c.pos_y >= 0) g_cfg_y = c.pos_y;
    if (c.scale > 0.0f) g_user_scale = c.scale;
    if (c.interval_ms > 0) g_interval_ms = (unsigned)c.interval_ms;
    if (c.states) g_states_min = c.states == 2;
    if (c.popup_ms == 0) g_popup_auto = 0;
    else if (c.popup_ms > 0) { g_popup_auto = 1; g_popup_hold = (unsigned)c.popup_ms; }
    if (c.mode >= 0) ovs_config_mode((unsigned)c.mode);
}

void par_overlay_init(const char* dir)
{
    char p[MAX_PATH * 2], text[2048], env[512], where[48]; FILE* f;
    ovs_attach(&g_ctl->overlay_mode, &g_ctl->overlay_status);            // the switch and the status live in the control block (par_overlay_state.c)
    ovs_attach_pos(&g_ctl->overlay_pos);                                  // and so does the position, which the panel and the key move
    ovs_config_mode(OVL_MODE_SIMPLE);                                     // on by default; par_overlay.txt saying "off" (or PXPAR_OVERLAY=off) switches it off
    snprintf(p, sizeof(p), "%spar_overlay.txt", dir ? dir : "");
    f = fopen(p, "r");
    if (f) {
        size_t n = fread(text, 1, sizeof(text) - 1, f); const char* t = text; text[n] = 0; fclose(f);
        if (n >= 2 && (unsigned char)text[0] == 0xFF && (unsigned char)text[1] == 0xFE) {                       // UTF-16 with a mark (PowerShell's > writes it): keep the low bytes, '?' for anything else
            size_t k = 0;
            for (size_t i = 2; i + 1 < n; i += 2) text[k++] = text[i + 1] == 0 ? text[i] : '?';
            text[k] = 0;
        } else if (n >= 3 && (unsigned char)t[0] == 0xEF && (unsigned char)t[1] == 0xBB && (unsigned char)t[2] == 0xBF) t += 3;   // a UTF-8 mark (some editors write one)
        apply_config(t, "par_overlay.txt", OVL_MODE_SIMPLE);
    }
    if (GetEnvironmentVariableA("PXPAR_OVERLAY", env, sizeof(env)) > 0) apply_config(env, "PXPAR_OVERLAY", f ? -1 : OVL_MODE_SIMPLE);
    ovs_config_pos(g_cfg_x, g_cfg_y);
    ovl_pos_name(g_cfg_x, g_cfg_y, where, sizeof(where));
    logf_("par/overlay: %s (position %s, scale %.2f, refresh %u ms, states %s, mode popup %s%.1f s); switch it from the panel, or with F8 (on/off), F7 (simple/full), move it with the panel or Ctrl+Alt+M unless par_nokeys.txt exists",
          ovs_mode() == OVL_MODE_OFF ? "off" : ovs_mode() == OVL_MODE_FULL ? "full" : "simple",
          where, g_user_scale, g_interval_ms, g_states_min ? "min" : "all", g_popup_auto ? "" : "off, ", g_popup_hold / 1000.0);
}

// The mode popup's clock.  The refresh thread opens it (g_popup_t0) and says until when it is up (g_popup_until, 0 = not open); the render thread reads only that end, to know
// whether to draw while the card is off.  How far it is unfolded comes from the opening time published with the image (par_overlay_card / card_ready).
static volatile LONG g_popup_t0, g_popup_until;
static int popup_live(void) { LONG u = g_popup_until; return u != 0 && (LONG)((DWORD)u - GetTickCount()) > 0; }

// True while there is something to do for the Present hook: draw the card or the popup, or let go of the texture after the overlay was switched off.
static IDirect3DTexture9* g_tex;                 // D3DPOOL_MANAGED, A8R8G8B8, power-of-two size; only the render thread touches it
int par_overlay_showing(void) { return !ovs_failed() && !ovs_inert() && (ovs_mode() != OVL_MODE_OFF || popup_live()); }
int par_overlay_wanted(void) { return par_overlay_showing() || g_tex != NULL; }

void par_overlay_toggle(void) { ovs_toggle(); }
void par_overlay_cycle(void) { ovs_hotkey(); }
void par_overlay_move(void) { ovs_pos_hotkey(); }
void par_overlay_unavailable(unsigned code, const char* why) { ovs_unavailable(code, why); }
void par_overlay_frame9(void) { ovs_frame9(); }

// ================================================================================================ card refresh (background thread)
static CRITICAL_SECTION g_lock; static LONG g_lock_ready;           // guards the shared card image; neither thread waits on it for long
static unsigned* g_work; static int g_work_cap;                     // the refresh thread's own render target
static unsigned* g_shared; static int g_shared_cap, g_shared_w, g_shared_h;
static volatile LONG g_shared_gen;                                  // bumped whenever g_shared holds a new card
static DWORD g_last_refresh; static unsigned g_last_key;            // the layout of the last image (card, popup and its opening): a new one is rendered at once

// How the image is put together, published with its pixels.  Rows: the fixed part (the card, or the popup's own mode bar while the card is off) and the popup's body, which the
// render thread unfolds.  body_above: a card in a bottom corner, the body sits above the fixed part and grows upwards.
// detail_h: the full card's rows below the simple card (0 for any other image); while detail_anim they unfold (detail_open) or fold back from d0 on (F7), as the popup does.
typedef struct ImgLayout { int fixed_h, body_h, body_above, has_card; DWORD t0; unsigned hold; int detail_h, detail_anim, detail_open; DWORD d0; } ImgLayout;
static ImgLayout g_shared_lay;

// Mode changes, seen by the refresh thread every 100 ms.  A change must be seen twice in a row: the panel writes the two or three values of a request one after another, and
// a change from Exact to Pro Max must not open the popup for the Enhanced it passes through.  The mode the game starts in opens nothing.
static int g_level_seen = -2, g_level_pending = -2;                // -2: not seen yet
static int popup_tick(const ParCtl* c, DWORD now, int quiet)       // quiet: the full card shows the mode's info already, a change opens nothing (that would pop up later)
{
    int level = par_ctl_mode_level(c), open = 0;
    if (ovs_failed() || ovs_inert()) { InterlockedExchange(&g_popup_until, 0); return 0; }
    if (g_level_seen == -2) { if (level >= 0) g_level_seen = level; }
    else if (level != g_level_seen) {
        if (level == g_level_pending) { g_level_seen = level; g_level_pending = -2; open = g_popup_auto && level >= 0 && !quiet; }
        else g_level_pending = level;
    } else g_level_pending = -2;
    if (open) {
        DWORD t0 = now, since = (DWORD)(now - (DWORD)g_popup_t0);
        if (popup_live() && since < OVL_POPUP_UNFOLD_MS + g_popup_hold) t0 = now - OVL_POPUP_UNFOLD_MS;   // open already: show the new mode at once and keep it open
        g_popup_t0 = (LONG)t0;
        { DWORD until = t0 + OVL_POPUP_UNFOLD_MS + g_popup_hold + OVL_POPUP_FOLD_MS; InterlockedExchange(&g_popup_until, (LONG)(until ? until : 1)); }
    }
    return popup_live();
}

// The user's in-game keys by name (par_shortcuts.h reads unhobblex_shortcuts.txt next to the loader at most every half second), "" for one that is switched off.
static void key_name(unsigned b, char* out, int n)
{
    unsigned vk = b & 255u; char base[OVL_KEY_LEN]; UINT ch;
    if (vk >= VK_F1 && vk <= VK_F24) snprintf(base, sizeof(base), "F%u", vk - VK_F1 + 1);
    else if ((vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z')) snprintf(base, sizeof(base), "%c", (char)vk);
    else if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) snprintf(base, sizeof(base), "NUM %u", vk - VK_NUMPAD0);
    else switch (vk) {
    case VK_SPACE: snprintf(base, sizeof(base), "SPACE"); break;
    case VK_SHIFT: case VK_LSHIFT: case VK_RSHIFT: snprintf(base, sizeof(base), "SHIFT"); break;
    case VK_CONTROL: case VK_LCONTROL: case VK_RCONTROL: snprintf(base, sizeof(base), "CTRL"); break;
    case VK_MENU: case VK_LMENU: case VK_RMENU: snprintf(base, sizeof(base), "ALT"); break;
    case VK_TAB: snprintf(base, sizeof(base), "TAB"); break;
    case VK_RETURN: snprintf(base, sizeof(base), "ENTER"); break;
    case VK_BACK: snprintf(base, sizeof(base), "BACKSPACE"); break;
    case VK_CAPITAL: snprintf(base, sizeof(base), "CAPS"); break;
    case VK_LEFT: snprintf(base, sizeof(base), "LEFT"); break;
    case VK_RIGHT: snprintf(base, sizeof(base), "RIGHT"); break;
    case VK_UP: snprintf(base, sizeof(base), "UP"); break;
    case VK_DOWN: snprintf(base, sizeof(base), "DOWN"); break;
    case VK_INSERT: snprintf(base, sizeof(base), "INS"); break;
    case VK_DELETE: snprintf(base, sizeof(base), "DEL"); break;
    case VK_HOME: snprintf(base, sizeof(base), "HOME"); break;
    case VK_END: snprintf(base, sizeof(base), "END"); break;
    case VK_PRIOR: snprintf(base, sizeof(base), "PGUP"); break;
    case VK_NEXT: snprintf(base, sizeof(base), "PGDN"); break;
    case VK_LBUTTON: case VK_RBUTTON: case VK_MBUTTON: case VK_XBUTTON1: case VK_XBUTTON2:
        snprintf(base, sizeof(base), "MOUSE %u", vk == VK_LBUTTON ? 1u : vk == VK_RBUTTON ? 2u : vk == VK_MBUTTON ? 3u : vk == VK_XBUTTON1 ? 4u : 5u); break;
    default:                                                                    // punctuation as the keyboard layout prints it, else the code
        ch = MapVirtualKeyA(vk, MAPVK_VK_TO_CHAR) & 0x7FFFu;
        if (ch > 32 && ch < 127) snprintf(base, sizeof(base), "%c", (char)toupper((int)ch)); else snprintf(base, sizeof(base), "KEY %u", vk);
    }
    snprintf(out, (size_t)n, "%s%s%s%s", (b & 0x200u) ? "CTRL+" : "", (b & 0x100u) ? "ALT+" : "", (b & 0x400u) ? "SHIFT+" : "", base);
}
static void read_keys(OvlKeys* k, int keys_disabled)
{
    memset(k, 0, sizeof(*k));
    if (keys_disabled) return;                                                  // par_nokeys.txt: the loader reads no keys at all
    for (int i = 0; i < OVL_KEY_COUNT; ++i) {
        unsigned b = par_shortcut(i);
        if (i != OVL_KEY_RECORD && (b & PK_ENABLED)) key_name(b, k->name[i], OVL_KEY_LEN);
    }
}

static void popup_info(const ParCtl* c, OvlPopup* p)
{
    p->game = (int)c->game; p->level = par_ctl_mode_level(c);
    p->threads = c->enabled ? (c->threads > 2 ? c->threads : 2) : 1;
    p->adaptive = c->game == PC_GAME_BL2 && (p->level == 2 || p->level == 3) ? c->bl2_adaptive_mode == 1 && !c->budget_bench : -1;
    p->budget_fixed = (int)par_budget_fixed(c); p->budget_fps = (int)par_budget_fps(c); p->budget_bench = c->budget_bench != 0;
    p->keys_disabled = (c->fps_state & 16u) != 0;
    read_keys(&p->keys, p->keys_disabled);
}

static ULONGLONG ft64(FILETIME f) { return ((ULONGLONG)f.dwHighDateTime << 32) | f.dwLowDateTime; }
static double clamp01(double v) { return v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v); }

// busy share of the whole machine and of this process, since the previous call (smoothed lightly, like the panel's core bars)
static void sample_cpu(double* total, double* game)
{
    static ULONGLONG p_idle, p_kern, p_user, p_pk, p_pu; static int have; static double t = -1.0, g = -1.0;
    FILETIME i, k, u, c, e, pk, pu;
    if (GetSystemTimes(&i, &k, &u) && GetProcessTimes(GetCurrentProcess(), &c, &e, &pk, &pu)) {
        ULONGLONG idle = ft64(i), kern = ft64(k), user = ft64(u), pkern = ft64(pk), puser = ft64(pu);
        if (have) {
            ULONGLONG dtot = (kern - p_kern) + (user - p_user);            // kernel time includes the idle time; the sum covers every logical processor
            if (dtot > 0) {
                double nt = clamp01(1.0 - (double)(idle - p_idle) / (double)dtot), ng = clamp01((double)((pkern - p_pk) + (puser - p_pu)) / (double)dtot);
                t = t < 0.0 ? nt : t * 0.35 + nt * 0.65; g = g < 0.0 ? ng : g * 0.35 + ng * 0.65;
            }
        }
        p_idle = idle; p_kern = kern; p_user = user; p_pk = pkern; p_pu = puser; have = 1;
    }
    *total = t; *game = g;
}

// load of every logical processor (0..1) since the previous call, as the panel's core bars (Cores.cs): SystemProcessorPerformanceInformation, no performance counters.  Returns how many
// processors there are (the ones of this process's processor group, at most OVL_FULL_CPUS), 0 when they cannot be read.
typedef LONG (WINAPI* NtQsiFn)(ULONG cls, PVOID buf, ULONG len, PULONG ret);
typedef struct CpuPerf { LARGE_INTEGER idle, kernel, user, dpc, interrupt; ULONG count; } CpuPerf;     // SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION (48 bytes)
static int sample_cores(float* load)
{
    static NtQsiFn qsi; static int tried, n, have; static ULONGLONG p_idle[OVL_FULL_CPUS], p_busy[OVL_FULL_CPUS]; static float l[OVL_FULL_CPUS];
    CpuPerf buf[OVL_FULL_CPUS]; ULONG ret = 0;
    if (!tried) {
        SYSTEM_INFO si; HMODULE nt = GetModuleHandleA("ntdll.dll"); tried = 1;
        qsi = nt ? (NtQsiFn)(void*)GetProcAddress(nt, "NtQuerySystemInformation") : NULL;
        GetSystemInfo(&si); n = (int)si.dwNumberOfProcessors; if (n > OVL_FULL_CPUS) n = OVL_FULL_CPUS;
    }
    if (!qsi || n <= 0) return 0;
    if (qsi(8, buf, (ULONG)(sizeof(CpuPerf) * n), &ret) != 0 || ret < sizeof(CpuPerf) * n) { qsi = NULL; return 0; }
    for (int i = 0; i < n; ++i) {
        ULONGLONG idle = (ULONGLONG)buf[i].idle.QuadPart, busy = (ULONGLONG)buf[i].kernel.QuadPart + (ULONGLONG)buf[i].user.QuadPart;   // kernel time includes the idle time
        if (have && busy > p_busy[i]) { float v = (float)clamp01(1.0 - (double)(idle - p_idle[i]) / (double)(busy - p_busy[i])); l[i] = l[i] * 0.35f + v * 0.65f; }
        p_idle[i] = idle; p_busy[i] = busy; load[i] = l[i];
    }
    if (!have) { have = 1; return 0; }                                        // (the first call only sets the baseline)
    return n;
}

// Measured stage time per presented frame, weighted by recent parallel, small
// and Off call counts. Missing timing is unknown, not evidence of idle physics.
static int physx_per_frame(const ParCtl* c, double* wall_pf, double* work_pf)
{
    static DWORD snap_t; static unsigned snap_par, snap_small, snap_off, snap_frames;
    static int have, known, enabled; static double wall = -1, work = -1;
    DWORD now = GetTickCount();
    unsigned par=c->calls_par, small_calls=c->calls_small, off=c->calls_off, frames=c->frames_total;
    if (!have || enabled != (int)c->enabled) {
        have=1; known=0; enabled=(int)c->enabled;
        snap_t=now; snap_par=par; snap_small=small_calls; snap_off=off; snap_frames=frames;
    }
    if ((DWORD)(now-snap_t) >= 1000) {
        known=par_load_estimate(par-snap_par,small_calls-snap_small,off-snap_off,frames-snap_frames,
            c->avg_par_ms,c->avg_small_ms,c->avg_off_ms,c->avg_speedup,&wall,&work);
        snap_t=now; snap_par=par; snap_small=small_calls; snap_off=off; snap_frames=frames;
    }
    *wall_pf=known?wall:-1; *work_pf=known?work:-1;
    return known;
}

// The last physics steps from the control block's ring (ParCtl.hist), oldest first.  The slots the loader may be writing right now are left out.
static int read_steps(const ParCtl* c, float* ms, unsigned char* fl, int max)
{
    unsigned total = *(volatile unsigned*)&c->hist_total; int n = (int)(total < PARCTL_HIST - 16 ? total : PARCTL_HIST - 16);
    if (n > max) n = max;
    for (int i = 0; i < n; ++i) { const ParHist* h = &c->hist[(total - (unsigned)n + (unsigned)i) % PARCTL_HIST]; ms[i] = h->ms; fl[i] = (unsigned char)(h->flags & 3u); }
    return n;
}

static float current_scale(void)
{
    float s = (float)g_bb_h / 1080.0f * g_user_scale;                  // the card is designed for a 1080p-high window
    return s < 0.75f ? 0.75f : (s > 4.0f ? 4.0f : s);
}

// What the cards show, sampled at the refresh interval (the full card is re-rendered more often than that for its strip, with the same numbers in between).
static OvlInfo g_in; static float g_cores[OVL_FULL_CPUS]; static int g_ncores; static float g_step_ms[PARCTL_HIST]; static unsigned char g_step_fl[PARCTL_HIST]; static int g_nsteps;
static double g_work_pf = -1.0; static DWORD g_sampled;
static OvlHaul g_haul; static DWORD g_haul_t;
#define FULL_FRAME_MS 100                                                      // the strip moves at 10 frames a second (the refresh thread runs every 100 ms)

static void sample(const ParCtl* c, int full)
{
    OvlInfo* in = &g_in;
    memset(in, 0, sizeof(*in));
    ovl_stats((const OvlFrame*)c->frames, PARCTL_FRAMES, *(volatile unsigned*)&c->frames_total, par_ctl_now_ms(), 30000, &in->st);
    in->hook_ok = c->hook_ok != 0; in->enabled = c->enabled != 0; in->threads = c->threads;
    in->enhanced = par_ctl_mode_level(c) == 2 || par_ctl_mode_level(c) == 3;
    in->promax = par_ctl_mode_level(c) == 3;
    in->gpu = par_ctl_on_gpu(c);
    in->keys_disabled = (c->fps_state & 16u) != 0;
    read_keys(&in->keys, in->keys_disabled);
    if (!in->hook_ok || !physx_per_frame(c, &in->physx_ms, &g_work_pf)) { in->physx_ms = -1.0; g_work_pf = -1.0; }
    sample_cpu(&in->cpu_total, &in->cpu_game);
    g_ncores = sample_cores(g_cores);                                          // (the simple card shows the busiest one)
    in->cpu_top = -1.0;
    for (int i = 0; i < g_ncores; ++i) if (g_cores[i] > in->cpu_top) in->cpu_top = g_cores[i];
    {   // the game's share of the whole machine in processors' worth: GetSystemTimes counts every logical processor of every group
        static DWORD nproc; if (!nproc) { nproc = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS); if (!nproc) nproc = 1; }
        in->game_cores = in->cpu_game >= 0.0 ? in->cpu_game * (double)nproc : -1.0;
    }
    if (full) g_nsteps = in->hook_ok ? read_steps(c, g_step_ms, g_step_fl, PARCTL_HIST) : 0;
}

// Simple <-> full (F7, or the panel): the full card unfolds from the simple one and folds back into it, with the popup's curves.  The refresh thread keeps the direction and
// the start; while folding it still renders the full card, and the simple one once the fold is over.  -1: no card shown (switching it on shows it as it is, no animation).
static int g_full_open = -1, g_full_anim; static DWORD g_full_t0;
static int g_card_was;                                                          // the card was on at the previous tick
static void full_transition(int card, int want_full, DWORD now)
{
    if (!card) { g_full_open = -1; g_full_anim = 0; return; }
    if (g_full_open < 0) { g_full_open = want_full; g_full_anim = 0; return; }
    if (want_full != g_full_open) {                                             // the other way, from the height the card has now
        float r = g_full_anim ? ovl_detail_reveal(now - g_full_t0, g_full_open) : (g_full_open ? 1.0f : 0.0f);
        g_full_open = want_full; g_full_anim = 1; g_full_t0 = now - ovl_detail_elapsed(r, want_full);
        if (want_full) InterlockedExchange(&g_popup_until, 0);                  // the full card shows the mode's info: a popup open under the simple card goes
    }
    if (g_full_anim && (DWORD)(now - g_full_t0) >= (DWORD)(g_full_open ? OVL_POPUP_UNFOLD_MS : OVL_POPUP_FOLD_MS)) g_full_anim = 0;
}

void par_overlay_tick(void)
{
    DWORD now; OvlPopup pp; OvlFull fu; ImgLayout lay; ParCtl* c = g_ctl; int w = 0, h = 0, cw = 0, ch = 0, pw = 0, ph = 0, hh = 0, sw = 0, sh = 0, card, full, popup, header = 0, fx, fy, above; float sc; unsigned key;
    card = ovs_tick();                                                          // (logs a change from the panel, forces off what cannot work)
    ovs_pos_tick();                                                             // (the same for the position)
    ovs_pos(&fx, &fy); above = ovl_pos_above(fy);                               // the popup opens upwards from a card in the lower half of the screen
    now = GetTickCount();
    if (g_card_was && !card) InterlockedExchange(&g_popup_until, 0);            // switched off: an open popup goes with the card (else it would stay on its own until it folds)
    g_card_was = card;
    full_transition(card, card && ovs_mode() == OVL_MODE_FULL, now);
    full = card && (g_full_open == 1 || g_full_anim);                           // folding back: the full card until it has folded away
    popup = popup_tick(c, now, full) && !full;                                  // (the full card has the mode's info open all the time)
    if ((!card && !popup) || !g_bb_known) { g_last_key = 0; g_haul.primed = 0; return; }   // (until the render thread has seen the back buffer, the scale would be a guess)
    key = 1u | (card ? 2u : 0u) | (full ? 8u : 0u) | (popup ? 4u ^ ((unsigned)g_popup_t0 << 4) : 0u);
    if (g_full_anim) key ^= 0x80000000u ^ ((unsigned)g_full_t0 * 2654435761u) ^ (unsigned)g_full_open;   // a fold or unfold starting is published at once
    key = key << 1 | (unsigned)above;                                           // (an image laid out for the other direction is rendered again at once)
    if (key == g_last_key && (DWORD)(now - g_last_refresh) < (full ? FULL_FRAME_MS - 20u : g_interval_ms)) return;   // (-20: the 100 ms tick must not just miss it)
    if (!InterlockedCompareExchange(&g_lock_ready, 1, 0)) InitializeCriticalSection(&g_lock);

    memset(&lay, 0, sizeof(lay));
    if (key != g_last_key || (DWORD)(now - g_sampled) >= g_interval_ms - 20u) { sample(c, full); g_sampled = now; }
    sc = current_scale();
    if (full) {                                                                 // the strip's clock runs on real time between renders
        double fps = g_in.st.valid ? g_in.st.fps_now : 0.0, fms = g_in.st.valid ? g_in.st.frame_ms : 0.0;
        int thr = g_in.enabled ? (g_in.threads > 2 ? g_in.threads : 2) : 1;
        ovl_haul_step(&g_haul, g_haul.primed ? (now - g_haul_t) / 1000.0 : 0.0, fps, g_work_pf, fms > 0.0 && g_in.physx_ms >= 0.0 ? g_in.physx_ms / fms : -1.0, thr);
        g_haul_t = now;
        memset(&fu, 0, sizeof(fu));
        fu.in = g_in; popup_info(c, &fu.mode); fu.cpu = g_cores; fu.cpu_n = g_ncores; fu.step_ms = g_step_ms; fu.step_flags = g_step_fl; fu.step_n = g_nsteps;
        fu.haul = &g_haul; fu.threads = thr; fu.load_ms = g_work_pf;
        {   // the threads that really pulled: the last parallel step's woken helpers plus the game's thread, if parallel steps are most of the recent ones (else one)
            int par = 0, ser = 0; for (int i = g_nsteps > 60 ? g_nsteps - 60 : 0; i < g_nsteps; ++i) { if (g_step_fl[i] == OVL_STEP_PAR) ++par; else ++ser; }
            fu.workers = !g_in.enabled ? 1 : par > 0 && par >= ser ? (int)c->last_woken + 1 : 1;
        }
        ovl_render_full(NULL, 0, &fu, sc, &cw, &ch);
    } else {
        g_haul.primed = 0;
        if (card) ovl_simple_size(sc, &cw, &ch);
    }
    lay.body_above = above;
    if (popup) { popup_info(c, &pp); header = card ? 0 : lay.body_above ? 2 : 1; ovl_render_popup(NULL, 0, &pp, sc, header, &pw, &ph, &hh); }
    w = card ? cw : pw; h = ch + ph;                                           // (the popup is as wide as the card: the two stack into one image)
    if (w * h > g_work_cap) { free(g_work); g_work = (unsigned*)malloc((size_t)w * h * sizeof(unsigned)); g_work_cap = g_work ? w * h : 0; }
    if (!g_work) return;
    {   // the popup below the card, or above it in a bottom corner
        int card_row = popup && lay.body_above ? ph : 0, popup_row = popup && !lay.body_above ? ch : 0;
        if (full && !ovl_render_full(g_work, w * ch, &fu, sc, &cw, &ch)) return;
        if (card && !full && !ovl_render_simple(g_work + (size_t)card_row * w, w * ch, &g_in, sc, &cw, &ch)) return;
        if (popup && !ovl_render_popup(g_work + (size_t)popup_row * w, w * ph, &pp, sc, header, &pw, &ph, &hh)) return;
    }
    lay.has_card = card; lay.fixed_h = card ? ch : hh; lay.body_h = popup ? ph - hh : 0; lay.t0 = (DWORD)g_popup_t0; lay.hold = g_popup_hold;
    if (full) { ovl_simple_size(sc, &sw, &sh); lay.detail_h = ch > sh ? ch - sh : 0; lay.detail_anim = g_full_anim; lay.detail_open = g_full_open == 1; lay.d0 = g_full_t0; }
    if (!TryEnterCriticalSection(&g_lock)) return;                     // the render thread is copying the previous card: try again at the next tick
    if (w * h > g_shared_cap) { free(g_shared); g_shared = (unsigned*)malloc((size_t)w * h * sizeof(unsigned)); g_shared_cap = g_shared ? w * h : 0; }
    if (g_shared) { memcpy(g_shared, g_work, (size_t)w * h * sizeof(unsigned)); g_shared_w = w; g_shared_h = h; g_shared_lay = lay; InterlockedIncrement(&g_shared_gen); }
    LeaveCriticalSection(&g_lock);
    g_last_refresh = now; g_last_key = key;
}

// ================================================================================================ Direct3D 9 drawing (the game's render thread)
#define OVL_FVF (D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1)
typedef struct OvlVertex { float x, y, z, rhw; DWORD color; float u, v; } OvlVertex;

// Everything one frame holds on to.  Kept in a static (only the render thread uses it) so that frame_finish() can run after a fault as well.
typedef struct FrameCtx {
    IDirect3DDevice9* d;
    IDirect3DSurface9 *bb, *rt, *ds;
    IDirect3DStateBlock9* sb;
    int sb_captured;                             // the block holds the game's state
    int recording;                               // BeginStateBlock without EndStateBlock yet (states=min): the game's own state calls would be recorded, not applied
    int rt_changed;                              // we replaced the render target / depth surface
    int in_scene;                                // BeginScene succeeded, EndScene not called yet
    int tex_locked;                              // LockRect on g_tex, not unlocked yet
    int lock_held;                               // g_lock is held by the render thread
} FrameCtx;
static FrameCtx g_fc;

static IDirect3DDevice9* g_dev;                  // the device the texture belongs to (no reference is held on the device itself)
static int g_tex_w, g_tex_h, g_card_w, g_card_h; // texture size; size of the card inside it
static LONG g_uploaded_gen, g_staged_gen;
static unsigned* g_stage; static int g_stage_cap, g_stage_w, g_stage_h;   // render thread's private copy of the latest card
static ImgLayout g_stage_lay;
static volatile LONG g_busy;
static int g_fail, g_logged_ok;                  // failures since the last successful draw; the first successful draw is logged once

static int pow2_at_least(int n) { int p = 16; while (p < n) p <<= 1; return p; }

// ---- shared with the Direct3D 10/11 path (par_overlay_dxgi.c): it draws on the game's render thread too, with the same card, busy flag and placement rules
int par_overlay_busy_enter(void) { return InterlockedExchange(&g_busy, 1) == 0; }          // 1 when this thread may draw now (one draw at a time, whatever the API)
void par_overlay_busy_leave(void) { InterlockedExchange(&g_busy, 0); }
void par_overlay_backbuffer(unsigned w, unsigned h) { g_bb_w = (LONG)w; g_bb_h = (LONG)h; g_bb_known = 1; }    // the size the card is scaled to; the first call lets the first card be rendered
void par_overlay_origin(int bw, int bh, int cw, int ch, int* x, int* y)       // (ovl_place is portable, tested in overlay_preview.c)
{
    int fx, fy;
    ovs_pos(&fx, &fy);
    ovl_place(fx, fy, g_stage_lay.body_above, bw, bh, cw, ch, g_stage_lay.fixed_h, x, y);   // (the layout of the image being drawn: the card keeps its place while the popup unfolds)
}
static void stage_card(int* lock_held);

// Which rows of the staged image to show this frame: the fixed part and as much of the popup's body as is unfolded now.  0 = nothing (the card was switched off and the image
// still has it; or the popup alone and folded away).
static int visible_rows(int* r0, int* vis)
{
    const ImgLayout* l = &g_stage_lay; int body = 0;
    if (l->has_card && ovs_mode() == OVL_MODE_OFF) return 0;                    // (the refresh thread renders the image without it within 100 ms)
    if (l->detail_h > 0 && l->detail_anim) {                                    // the full card unfolding from / folding into the simple one: its top rows, growing or shrinking
        float r = ovl_detail_reveal((unsigned)(GetTickCount() - l->d0), l->detail_open);
        *vis = l->fixed_h - l->detail_h + (int)(r * (float)l->detail_h + 0.5f);
        if (*vis > g_stage_h) *vis = g_stage_h;
        *r0 = 0;
        return *vis > 0;
    }
    if (l->body_h > 0) body = (int)(ovl_popup_reveal((unsigned)(GetTickCount() - l->t0), l->hold) * (float)l->body_h + 0.5f);
    if (!l->has_card && body == 0) return 0;
    *vis = l->fixed_h + body;
    if (*vis > g_stage_h) *vis = g_stage_h;
    *r0 = l->body_above ? g_stage_h - *vis : 0;
    return *vis > 0;
}

int par_overlay_card(const unsigned** px, int* w, int* h, unsigned* gen, int* lock_held)
{
    int r0 = 0, vis = 0;
    if (g_shared_gen == 0) return 0;
    stage_card(lock_held);
    if (g_staged_gen == 0 || g_stage_w <= 0 || g_stage_h <= 0 || !g_stage) return 0;
    if (!visible_rows(&r0, &vis)) return 0;
    *px = g_stage + (size_t)r0 * g_stage_w; *w = g_stage_w; *h = vis; *gen = (unsigned)g_staged_gen;
    return 1;
}
void par_overlay_unlock(int* lock_held) { if (*lock_held) { LeaveCriticalSection(&g_lock); *lock_held = 0; } }    // for a fault handler: the card lock must not stay held
unsigned par_overlay_status(void) { return ovs_status(); }

// Direct3D 9 resources keep their device alive, so the texture is let go as soon as the overlay is off, has failed, or the game presents with another device.
static void drop_texture(void)
{
    if (g_tex) { IDirect3DTexture9_Release(g_tex); g_tex = NULL; }
    g_tex_w = g_tex_h = g_card_w = g_card_h = 0; g_uploaded_gen = 0;
}

// Puts the device back the way the game left it and releases what the frame holds.  Order matters: end our scene, put the render target back (that resets
// the viewport), then apply the state block (which restores the viewport and everything else).  Also runs after a fault.
static void frame_finish(void)
{
    FrameCtx* f = &g_fc;
    if (f->lock_held) { LeaveCriticalSection(&g_lock); f->lock_held = 0; }
    if (f->tex_locked && g_tex) { IDirect3DTexture9_UnlockRect(g_tex, 0); f->tex_locked = 0; }
    if (f->d && f->recording) {                                               // only after a fault between Begin and EndStateBlock: close the recording first
        IDirect3DStateBlock9* junk = NULL;
        IDirect3DDevice9_EndStateBlock(f->d, &junk);
        if (junk) IDirect3DStateBlock9_Release(junk);
        f->recording = 0;
    }
    if (f->d) {
        if (f->in_scene) { IDirect3DDevice9_EndScene(f->d); f->in_scene = 0; }
        if (f->rt_changed) { IDirect3DDevice9_SetRenderTarget(f->d, 0, f->rt); IDirect3DDevice9_SetDepthStencilSurface(f->d, f->ds); f->rt_changed = 0; }
        if (f->sb && f->sb_captured) IDirect3DStateBlock9_Apply(f->sb);
    }
    if (f->sb) IDirect3DStateBlock9_Release(f->sb);
    if (f->ds) IDirect3DSurface9_Release(f->ds);
    if (f->rt) IDirect3DSurface9_Release(f->rt);
    if (f->bb) IDirect3DSurface9_Release(f->bb);
    memset(f, 0, sizeof(*f));
}

// Copies the newest card the refresh thread published into the render thread's private buffer g_stage.  Never waits: if the refresh thread is publishing right now, the previous
// card stays for this frame.  g_lock is held only for the memory copy (no Direct3D call under the lock); *lock_held says so while it is, for a fault handler.
static void stage_card(int* lock_held)
{
    if (!TryEnterCriticalSection(&g_lock)) return;
    *lock_held = 1;
    if (g_staged_gen != g_shared_gen && g_shared_w > 0 && g_shared_h > 0) {
        int n = g_shared_w * g_shared_h;
        if (n > g_stage_cap) { free(g_stage); g_stage = (unsigned*)malloc((size_t)n * sizeof(unsigned)); g_stage_cap = g_stage ? n : 0; g_staged_gen = 0; }   // (a failed allocation leaves "no card", not a stale one)
        if (g_stage) { memcpy(g_stage, g_shared, (size_t)n * sizeof(unsigned)); g_stage_w = g_shared_w; g_stage_h = g_shared_h; g_stage_lay = g_shared_lay; g_staged_gen = g_shared_gen; }
    }
    *lock_held = 0; LeaveCriticalSection(&g_lock);
}

// Makes sure the texture holds the latest card.  Returns 1 when there is a card to draw, 0 when there is none yet, -1 when a Direct3D call failed.
static int card_ready(IDirect3DDevice9* d)
{
    FrameCtx* f = &g_fc;
    if (g_shared_gen == 0) return 0;
    if (g_dev != d) { drop_texture(); g_dev = d; }                        // another device: the old texture belonged to the old one (Release is still valid)
    stage_card(&f->lock_held);
    if (g_staged_gen == 0 || g_stage_w <= 0 || g_stage_h <= 0) return 0;
    if (!g_tex || g_stage_w > g_tex_w || g_stage_h > g_tex_h) {
        int tw = pow2_at_least(g_stage_w), th = pow2_at_least(g_stage_h); HRESULT hr;
        drop_texture();
        hr = IDirect3DDevice9_CreateTexture(d, (UINT)tw, (UINT)th, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &g_tex, NULL);
        if (FAILED(hr) || !g_tex) { logf_("par/overlay: CreateTexture(%dx%d, managed) failed: %08X", tw, th, (unsigned)hr); g_tex = NULL; return -1; }
        g_tex_w = tw; g_tex_h = th;
    }
    if (g_uploaded_gen != g_staged_gen) {
        D3DLOCKED_RECT lr; HRESULT hr = IDirect3DTexture9_LockRect(g_tex, 0, &lr, NULL, 0);
        if (FAILED(hr)) { logf_("par/overlay: LockRect failed: %08X", (unsigned)hr); return -1; }
        f->tex_locked = 1;
        for (int y = 0; y < g_stage_h; ++y) memcpy((BYTE*)lr.pBits + (size_t)y * lr.Pitch, g_stage + (size_t)y * g_stage_w, (size_t)g_stage_w * 4);
        IDirect3DTexture9_UnlockRect(g_tex, 0); f->tex_locked = 0;
        g_card_w = g_stage_w; g_card_h = g_stage_h; g_uploaded_gen = g_staged_gen;
    }
    return g_card_w > 0 ? 1 : 0;
}

// `fail` collects failures of the state calls in set_card_states.
#define CHK(call)         do { if (FAILED(call)) fail = 1; } while (0)
#define RS(d, s, v)       CHK(IDirect3DDevice9_SetRenderState(d, s, (DWORD)(v)))
#define TSS(d, n, t, v)   CHK(IDirect3DDevice9_SetTextureStageState(d, n, t, (DWORD)(v)))
#define SMP(d, n, t, v)   CHK(IDirect3DDevice9_SetSamplerState(d, n, t, (DWORD)(v)))

// THE list of what the card changes (everything else is restored from the state block afterwards): alpha blended, no depth, no culling, no shaders,
// no instancing or N-patches, point sampling, texture x vertex colour, writes to all channels without sRGB conversion, and the card texture.
// With states=min this function runs twice, once while a state block is recording (nothing is applied, the block learns which states to save) and once
// for real, so what is saved and what is changed cannot differ.  That is why everything the card touches, including what DrawPrimitiveUP clobbers
// (stream 0, the indices) and what SetRenderTarget resets (viewport, scissor rectangle), is set here and nowhere else.  Returns non-zero if any call failed.
static int set_card_states(IDirect3DDevice9* d, UINT bw, UINT bh)
{
    D3DVIEWPORT9 vp; RECT sr; int fail = 0;
    vp.X = 0; vp.Y = 0; vp.Width = bw; vp.Height = bh; vp.MinZ = 0.0f; vp.MaxZ = 1.0f;
    sr.left = 0; sr.top = 0; sr.right = (LONG)bw; sr.bottom = (LONG)bh;
    CHK(IDirect3DDevice9_SetViewport(d, &vp));
    CHK(IDirect3DDevice9_SetScissorRect(d, &sr));
    CHK(IDirect3DDevice9_SetVertexShader(d, NULL)); CHK(IDirect3DDevice9_SetPixelShader(d, NULL));
    CHK(IDirect3DDevice9_SetFVF(d, OVL_FVF));
    CHK(IDirect3DDevice9_SetStreamSource(d, 0, NULL, 0, 0)); CHK(IDirect3DDevice9_SetIndices(d, NULL));
    CHK(IDirect3DDevice9_SetStreamSourceFreq(d, 0, 1)); CHK(IDirect3DDevice9_SetNPatchMode(d, 0.0f));
    RS(d, D3DRS_FILLMODE, D3DFILL_SOLID); RS(d, D3DRS_SHADEMODE, D3DSHADE_GOURAUD);
    RS(d, D3DRS_ZENABLE, FALSE); RS(d, D3DRS_ZWRITEENABLE, FALSE); RS(d, D3DRS_STENCILENABLE, FALSE);
    RS(d, D3DRS_ALPHATESTENABLE, FALSE); RS(d, D3DRS_CULLMODE, D3DCULL_NONE);
    RS(d, D3DRS_ALPHABLENDENABLE, TRUE); RS(d, D3DRS_BLENDOP, D3DBLENDOP_ADD); RS(d, D3DRS_SRCBLEND, D3DBLEND_SRCALPHA); RS(d, D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    RS(d, D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
    RS(d, D3DRS_SCISSORTESTENABLE, FALSE); RS(d, D3DRS_CLIPPING, TRUE); RS(d, D3DRS_CLIPPLANEENABLE, 0);
    RS(d, D3DRS_FOGENABLE, FALSE); RS(d, D3DRS_SPECULARENABLE, FALSE); RS(d, D3DRS_LIGHTING, FALSE);
    RS(d, D3DRS_MULTISAMPLEMASK, 0xFFFFFFFFu);
    RS(d, D3DRS_COLORWRITEENABLE, 0xF); RS(d, D3DRS_COLORWRITEENABLE1, 0xF); RS(d, D3DRS_COLORWRITEENABLE2, 0xF); RS(d, D3DRS_COLORWRITEENABLE3, 0xF);
    RS(d, D3DRS_SRGBWRITEENABLE, FALSE);
    TSS(d, 0, D3DTSS_COLOROP, D3DTOP_MODULATE); TSS(d, 0, D3DTSS_COLORARG1, D3DTA_TEXTURE); TSS(d, 0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    TSS(d, 0, D3DTSS_ALPHAOP, D3DTOP_MODULATE); TSS(d, 0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE); TSS(d, 0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
    TSS(d, 0, D3DTSS_TEXCOORDINDEX, 0); TSS(d, 0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    TSS(d, 1, D3DTSS_COLOROP, D3DTOP_DISABLE); TSS(d, 1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    SMP(d, 0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP); SMP(d, 0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    SMP(d, 0, D3DSAMP_MAGFILTER, D3DTEXF_POINT); SMP(d, 0, D3DSAMP_MINFILTER, D3DTEXF_POINT); SMP(d, 0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    SMP(d, 0, D3DSAMP_SRGBTEXTURE, FALSE);
    CHK(IDirect3DDevice9_SetTexture(d, 0, (IDirect3DBaseTexture9*)g_tex));
    return fail;
}

// Saves what the card is about to change into f->sb (captured: it holds the game's values).  See the top of the file for the two ways.
// rw x rh is the size of the render target that is bound right now: with states=min the viewport and scissor rectangle are recorded at that size
// (the recorded values are replaced by Capture; recording them at the back buffer's size could be refused while a smaller target is bound).
static HRESULT save_state(IDirect3DDevice9* d, FrameCtx* f, UINT rw, UINT rh)
{
    HRESULT hr;
    if (g_states_min) {
        hr = IDirect3DDevice9_BeginStateBlock(d);                             // from here until EndStateBlock every state call is recorded and not applied
        if (FAILED(hr)) return hr;
        f->recording = 1;
        {
            int failed = set_card_states(d, rw, rh);
            hr = IDirect3DDevice9_EndStateBlock(d, &f->sb);                   // always closes the recording
            if (SUCCEEDED(hr)) f->recording = 0;                              // (when it failed the flag stays and frame_finish tries again)
            if (SUCCEEDED(hr) && failed) hr = E_FAIL;                         // a call failed while recording, so its state would not be saved: do not draw this frame
        }
    } else {
        hr = IDirect3DDevice9_CreateStateBlock(d, D3DSBT_ALL, &f->sb);
    }
    if (FAILED(hr)) return hr;
    if (!f->sb) return E_FAIL;
    return IDirect3DStateBlock9_Capture(f->sb);                               // (min: overwrites the recorded values with the game's current ones)
}

// Called from the Present hook on the game's render thread, before the real Present, once per frame of the game's main window.
void par_overlay_draw9(void* device)
{
    IDirect3DDevice9* d = (IDirect3DDevice9*)device; FrameCtx* f = &g_fc;
    D3DSURFACE_DESC bd, rd; HRESULT hr = S_OK; int status = 0, ready, r0 = 0, vis = 0;   // status: 1 drawn, 0 nothing to do, -1 something failed
    if (!par_overlay_showing()) { if (g_tex) drop_texture(); return; }        // switched off (and no popup): let go of the texture so the game's device is not kept alive by us
    if (!d) return;
    if (!par_overlay_busy_enter()) return;
    memset(f, 0, sizeof(*f)); f->d = d;
    if (IDirect3DDevice9_TestCooperativeLevel(d) != D3D_OK) goto done;       // lost or being reset: the game is busy with that
    hr = IDirect3DDevice9_GetBackBuffer(d, 0, 0, D3DBACKBUFFER_TYPE_MONO, &f->bb);
    if (FAILED(hr) || !f->bb) { status = -1; goto done; }
    hr = IDirect3DSurface9_GetDesc(f->bb, &bd);
    if (FAILED(hr)) { status = -1; goto done; }
    par_overlay_backbuffer(bd.Width, bd.Height);
    ready = card_ready(d);
    if (ready <= 0) { status = ready; goto done; }
    if (!visible_rows(&r0, &vis)) goto done;                                  // (the staged layout is the uploaded one: card_ready uploads every staged image)
    if ((UINT)g_card_w > bd.Width || (UINT)vis > bd.Height) goto done;        // a very small window: no room

    hr = IDirect3DDevice9_GetRenderTarget(d, 0, &f->rt);
    if (FAILED(hr) || !f->rt) { status = -1; goto done; }
    if (FAILED(IDirect3DSurface9_GetDesc(f->rt, &rd))) rd = bd;              // (the size of the target bound now; the back buffer's if that cannot be read)
    hr = save_state(d, f, rd.Width, rd.Height);
    if (FAILED(hr)) { status = -1; goto done; }
    f->sb_captured = 1;
    if (f->rt != f->bb) {                                                     // the game left another target bound: draw into the back buffer, then put it back
        IDirect3DDevice9_GetDepthStencilSurface(d, &f->ds);                   // may fail when there is none; ds then stays NULL
        IDirect3DDevice9_SetRenderTarget(d, 0, f->bb); IDirect3DDevice9_SetDepthStencilSurface(d, NULL); f->rt_changed = 1;
    }
    if (SUCCEEDED(IDirect3DDevice9_BeginScene(d))) {                          // fails when the game left a scene open: skip this frame
        OvlVertex v[4]; int cw = g_card_w, ch = vis, x0, y0;                  // the visible rows r0 .. r0 + vis of the image
        float u1 = (float)cw / (float)g_tex_w, v0 = (float)r0 / (float)g_tex_h, v1 = (float)(r0 + vis) / (float)g_tex_h;
        f->in_scene = 1;
        par_overlay_origin((int)bd.Width, (int)bd.Height, cw, ch, &x0, &y0);
        set_card_states(d, bd.Width, bd.Height);                              // (includes the card texture)
        for (int i = 0; i < 4; ++i) {                                         // triangle strip; -0.5 lines texels up with pixels in Direct3D 9
            v[i].x = (float)(x0 + (i & 1 ? cw : 0)) - 0.5f; v[i].y = (float)(y0 + (i & 2 ? ch : 0)) - 0.5f; v[i].z = 0.0f; v[i].rhw = 1.0f;
            v[i].color = 0xFFFFFFFFu; v[i].u = (i & 1) ? u1 : 0.0f; v[i].v = (i & 2) ? v1 : v0;
        }
        hr = IDirect3DDevice9_DrawPrimitiveUP(d, D3DPT_TRIANGLESTRIP, 2, v, sizeof(OvlVertex));
        status = SUCCEEDED(hr) ? 1 : -1;
        if (status == 1 && !g_logged_ok) {
            g_logged_ok = 1;
            logf_("par/overlay: first card drawn: %dx%d at (%d,%d) on a %ux%u back buffer (format %d), states %s", cw, ch, x0, y0, bd.Width, bd.Height, (int)bd.Format,
                  g_states_min ? "min" : "all");
        }
    }
done:
    frame_finish();                                                           // ends the scene, restores render target and state, releases everything
    if (status == 1) { g_fail = 0; if (ovs_mode() != OVL_MODE_OFF) ovs_drawn(); }   // (the popup alone does not make the card's status ACTIVE)
    else if (status < 0 && ++g_fail >= MAX_FAILS) {                           // many failed frames without a success: give up instead of disturbing the game
        drop_texture(); ovs_fault();
        logf_("par/overlay: Direct3D 9 calls keep failing (%d frames, last result %08X) - the overlay is switched off for this run", g_fail, (unsigned)hr);
    }
    par_overlay_busy_leave();
}

// The caller caught an exception in par_overlay_draw9.  Put the device back as far as that is possible and switch the overlay off for this run.
void par_overlay_fault(unsigned code)
{
    ovs_fault();
    logf_("par/overlay: exception %08X while drawing - the overlay is switched off for this run", code);
    __try { frame_finish(); }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        logf_("par/overlay: the device could not be cleaned up after the exception");
        __try { if (g_fc.recording && g_fc.d) { IDirect3DStateBlock9* junk = NULL; IDirect3DDevice9_EndStateBlock(g_fc.d, &junk); } }   // at least never leave it recording
        __except (EXCEPTION_EXECUTE_HANDLER) { }
        memset(&g_fc, 0, sizeof(g_fc));
    }
    par_overlay_busy_leave();
}
