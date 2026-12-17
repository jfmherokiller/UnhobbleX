// par_overlay.h - portable core of the in-game overlay: frame statistics, a small software rasterizer with its own font, and the card layouts.
//
// Nothing in here touches Windows or Direct3D, so it can be unit-tested and previewed on any machine (minisim/overlay_preview.c).
// par_overlay_gfx.c is the part that gets the pixels into a running game.  The functions below keep a glyph cache and are not thread-safe:
// call them from one thread (the loader uses its background thread).  Pixels are 32-bit 0xAARRGGBB (D3DFMT_A8R8G8B8 / DXGI B8G8R8A8).
#ifndef PAR_OVERLAY_H
#define PAR_OVERLAY_H

#define OVL_MODE_OFF     0
#define OVL_MODE_SIMPLE  1
#define OVL_MODE_FULL    2          // the simple card plus the mode's info, the stickmen strip, CPU bars per logical processor and the physics step chart

// One presented frame, laid out exactly like ParFrame in par_ctl.h (12 bytes: ms since the previous present, clock in ms, flags).
typedef struct OvlFrame { float ms; unsigned t_ms; unsigned flags; } OvlFrame;    // flags bit0: the PhysX hook was on when the frame was presented

// Same definitions as FpsStats in tools/UnhobbleX/UnhobbleX.cs, so the overlay and the panel agree.
typedef struct OvlStats {
    int valid;                      // at least one frame was presented in the last second
    double fps_now;                 // frames presented in the last second
    double frame_ms;                // mean frame time of those frames
    double fps_avg;                 // average over the window (frames above 2 s - loading screens, pauses - do not count)
    double fps_low1;                // the slowest 1 % of the frames in the window (at least one), averaged, as frames per second
    double fps_on, fps_off;         // averages over the frames presented with the hook on / off (0 = no such frames)
    int n, n_on, n_off;             // number of frames behind avg / on / off
} OvlStats;

// ring = the frame ring (ring_size entries), total = number of frames ever written, now_ms = clock of OvlFrame.t_ms.
// Frames older than window_ms are ignored; the newest frames come first in time, so only the ring's most recent entries are read.
void ovl_stats(const OvlFrame* ring, unsigned ring_size, unsigned total, unsigned now_ms, unsigned window_ms, OvlStats* out);

// The in-game keys, named for the cards: one name per action, in the order of par_shortcuts.h (PK_*, checked in par_overlay_gfx.c).  The loader fills them from the user's
// shortcuts ("F5", "CTRL+ALT+P", "SPACE"); "" = no key (switched off in the panel, or every in-game key off by par_nokeys.txt).  Upper-case printable ASCII, as the font has.
#define OVL_KEY_PREV     0
#define OVL_KEY_NEXT     1
#define OVL_KEY_OVERLAY  2          // F8: on / off
#define OVL_KEY_DETAILS  3          // F7: simple / full
#define OVL_KEY_TOGGLE   4          // Original PhysX <-> UnhobbleX
#define OVL_KEY_MOVE     5
#define OVL_KEY_RECORD   6          // (reserved, never shown)
#define OVL_KEY_RISE     7          // UnhobbleX Max flight (Borderlands 2, Mirror's Edge): hold to take off / rise
#define OVL_KEY_DESCEND  8
#define OVL_KEY_BOOST    9
#define OVL_KEY_CANCEL   10
#define OVL_KEY_FORWARD  11
#define OVL_KEY_BACK     12
#define OVL_KEY_LEFT     13
#define OVL_KEY_RIGHT    14
#define OVL_KEY_COUNT    15
#define OVL_KEY_LEN      16         // at most 15 characters a name
typedef struct OvlKeys { char name[OVL_KEY_COUNT][OVL_KEY_LEN]; } OvlKeys;

// Everything the simple card shows.  Unknown numbers are negative (physx_ms, cpu_*, game_cores), or stats.valid == 0.  Its third row: PHYSX = physx_ms as a share of the frame time,
// TOP CORE = cpu_top, GAME = game_cores; cpu_total is shown in the full card.
typedef struct OvlInfo {
    OvlStats st;
    int hook_ok;                    // the PhysX hook is installed on a recognised core
    int enabled;                    // the hook is switched on
    int enhanced;                   // Enhanced selected for a game that offers it
    int promax;                     // ... and its Pro Max step (enhanced is set too)
    int gpu;                        // NVIDIA GPU PhysX: the game's PhysX SDK runs on the graphics card (ParCtl.physx_processor); the CPU hook is off and the mode keys switch nothing
    int keys_disabled;              // par_nokeys.txt disables the in-game F5/F6 keys
    int threads;                    // threads used while on
    double physx_ms;                // milliseconds of fluid physics per frame
    double cpu_total;               // 0..1, busy share of the whole machine
    double cpu_game;                // 0..1, share of the whole machine used by the game process
    double cpu_top;                 // 0..1, load of the busiest logical processor (one thread flat out shows here, not in cpu_total)
    double game_cores;              // logical processors' worth of CPU time the game uses (cpu_game x their number)
    OvlKeys keys;                   // the mode bar names the mode keys (all "": it points to the panel's settings)
} OvlInfo;

// Options of par_overlay.txt / PXPAR_OVERLAY.  Words: simple|1, off|0, full|2, pos=tl|tm|tr|ml|mr|bl|bm|br|center (a place on the screen, see OVL_POS_* below),
// x=0..100 and y=0..100 (any place: percent of the way from the left / top edge to the right / bottom edge, decimals allowed; they refine pos=),
// scale=0.5..4, interval=100..5000 (ms), states=all|min (how the game's Direct3D state is saved, see par_overlay_gfx.c), popup=off|on|1..30 (the mode popup:
// off stops it opening on a mode change; a number is how many seconds it stays open, on = 4); case does not matter;
// '#' starts a comment that runs to the end of the line.
typedef struct OvlConfig {
    int mode;                       // OVL_MODE_*, or -1 when the text names none (the caller sets it to what an empty text means before parsing)
    int pos;                        // OVL_POS_* named by pos=, -1 = not given (or "center", which is no anchor: pos_x / pos_y say where)
    int pos_x, pos_y;               // permille (0..1000) of the free width / height from pos=, x= and y=; -1 = not given.  The caller sets all three to -1 before parsing
    float scale;                    // 0 = not given
    int interval_ms;                // 0 = not given
    int full;                       // "full" / "2" was used (mode is OVL_MODE_FULL then)
    int states;                     // 0 = not given, 1 = all, 2 = min
    int popup_ms;                   // popup=off|on|1..30 (seconds the mode popup stays open): 0 off, else ms; -1 = not given
} OvlConfig;
// Fields that the text does not name are left as they are.  Problems (unknown words, values out of range) are reported through note, if given.
void ovl_parse_config(const char* text, OvlConfig* cfg, void (*note)(const char* msg));

// Size of the simple card for a scale factor (1.0 = designed for a 1080p-high game window).  The size does not depend on the numbers shown.
void ovl_simple_size(float scale, int* w, int* h);

// Renders the simple card into px (w*h pixels, row stride = w).  Returns 1 on success.  If px is NULL or capacity_px is too small it
// returns 0 and still reports the size, so the caller can allocate.
int ovl_render_simple(unsigned* px, int capacity_px, const OvlInfo* in, float scale, int* w, int* h);

// Pixel layouts of a Direct3D 10/11 back buffer that the card can be written into (all 32 bits per pixel).  The card itself is 0xAARRGGBB words, which in memory are the bytes B, G, R, A.
#define OVL_PX_BGRA8  1     // B8G8R8A8 and B8G8R8X8 (UNORM, UNORM_SRGB or TYPELESS): the card's own words
#define OVL_PX_RGBA8  2     // R8G8B8A8 (UNORM, UNORM_SRGB or TYPELESS): red and blue swapped
// ---- where the card sits.  A position is two fractions, fx (across) and fy (down), in permille (0..1000) of the room the card has on each axis: 0 is against the left / top margin, 1000 against the
// right / bottom margin, 500 centred.  The eight anchors below are the corners and the middle of each edge; anything in between is a free position (option x= / y=, the panel's picker).
// The numbers are fractions of the room, not pixels, so a position means the same on every resolution and for every card size.
#define OVL_POS_TL 0                // top-left (the default)
#define OVL_POS_TR 1
#define OVL_POS_BL 2
#define OVL_POS_BR 3
#define OVL_POS_TM 4                // top, middle
#define OVL_POS_BM 5                // bottom, middle
#define OVL_POS_ML 6                // left side, middle
#define OVL_POS_MR 7                // right side, middle
#define OVL_POS_COUNT 8
#define OVL_POS_MAX 1000            // permille: the far edge
int  ovl_pos_anchor(int pos, int* fx, int* fy);                     // the permille position of an anchor; 0 (and the top-left corner) for a value that is none
int  ovl_pos_match(int fx, int fy);                                 // the anchor the position is at (within 2.5 % on both axes), else -1
void ovl_pos_next(int fx, int fy, int* nx, int* ny);                // the in-game key's step: clockwise to the next anchor (TL, TM, TR, MR, BR, BM, BL, ML); from a free position to the nearest anchor first
void ovl_pos_name(int fx, int fy, char* out, int n);                // "top-left" ... "left side", or "42% across, 60% down" for a free position; "centre" in the middle
int  ovl_pos_above(int fy);                                         // a card this far down opens its popup upwards (the lower half of the screen), else downwards
// Where the top-left pixel of an image of cw x ch pixels goes on a back buffer of bw x bh, a margin away from the edges (a 90th of the height, at least 6 pixels), and never outside the back buffer
// (an image nearly as wide or high as the buffer sits flush against the edges).  The image is the card with the mode popup's unfolded part: fixed_h rows of card (or the popup's own mode bar) and
// ch - fixed_h rows of popup body, above them when `above` and below them otherwise.  The position is that of the fixed part, so the card does not move while the popup unfolds.
// Returns 1, or 0 with (0, 0) when the image does not fit into the back buffer at all.
int ovl_place(int fx, int fy, int above, int bw, int bh, int cw, int ch, int fixed_h, int* x, int* y);
// The same for an anchor and an image that is all card (no popup); an unknown `pos` is the top-left corner.
int ovl_card_origin(int pos, int bw, int bh, int cw, int ch, int* x, int* y);

// Converts the card (w*h words 0xAARRGGBB) into the layout `kind` and writes w*h words to dst (dst == src is fine).  Returns 1, or 0 for an unknown kind or a missing buffer (nothing is written).
int ovl_convert_card(unsigned* dst, const unsigned* src, int w, int h, int kind);

// ---- the mode popup: on a mode change a panel unfolds from the card's mode bar - or, with the card switched off, from a mode bar of its own - lists
// what the selected mode does in this game and its controls, stays open a few seconds and folds back.  The background thread renders it once into the same image as the card;
// the render thread unfolds it by showing more of that image each frame (ovl_popup_reveal), so the animation costs no re-rendering.
#define OVL_GAME_NONE    0          // the game ids of par_ctl.h (PC_GAME_*), repeated so that this file stays portable (par_overlay_gfx.c checks they agree)
#define OVL_GAME_METRO   1
#define OVL_GAME_BL2     2
#define OVL_GAME_ARKHAM  3
#define OVL_GAME_MIRRORS 4
#define OVL_GAME_CRYO    5
#define OVL_GAME_MAFIA   6
#define OVL_GAME_ARKHAM_CITY 7
#define OVL_GAME_CM2     8
#define OVL_POPUP_COLS      40      // characters per line: what fits the card's width with the popup's margins
#define OVL_POPUP_LINES     12
#define OVL_POPUP_UNFOLD_MS 220
#define OVL_POPUP_FOLD_MS   260
#define OVL_POPUP_HOLD_MS   4000    // default time fully open (option popup=)
#define OVL_LINE_FEATURE 0          // what the mode does (bullet, bright)
#define OVL_LINE_KEY     1          // a control (under a "CONTROLS" rule, in the mode's colour)
#define OVL_LINE_NOTE    2          // a remark (grey)
typedef struct OvlPopup {
    int game;                       // OVL_GAME_*
    int level;                      // -1 no hook, 0 Off, 1 Exact, 2 Enhanced, 3 Pro Max, 4 NVIDIA GPU PhysX (par_ctl_mode_level)
    int threads;                    // threads in use (1 when Off)
    int adaptive;                   // Borderlands 2's Adaptive 60 FPS: 1 on, 0 off, -1 not applicable
    int budget_fixed;               // cloth effort budget in force: fixed percent, 0 = adaptive (par_budget_fixed); budget_bench: a benchmark's lock
    int budget_fps;                 // the adaptive target; 0 = 60 (a preview or an older caller)
    int budget_bench;
    int keys_disabled;              // par_nokeys.txt: no in-game keys to point to
    OvlKeys keys;                   // listed under CONTROLS (all "": a line pointing to the panel's settings)
} OvlPopup;
typedef struct OvlLine { char text[OVL_POPUP_COLS + 1]; int kind; } OvlLine;
int ovl_popup_lines(const OvlPopup* p, OvlLine* out, int max);     // the popup's lines for that game and mode; returns how many (at most max)
int ovl_level(const OvlInfo* in);                                  // the mode an OvlInfo shows, as OvlPopup.level
const char* ovl_mode_label(int level);                             // "ORIGINAL PHYSX", "UNHOBBLEX", "UNHOBBLEX+", "UNHOBBLEX MAX", "NO HOOK"
unsigned ovl_mode_colour(int level);                               // 0xRRGGBB: the panel's colour of that mode
// header: 0 none (the card's mode bar is right next to the popup), 1 a mode bar of its own on top, 2 at the bottom (a card in a bottom corner unfolds upwards).
// Sizing and rendering work like ovl_render_simple; the width is the card's, so the two stack into one image.  *header_h (may be NULL) gets the mode bar's height.
int ovl_render_popup(unsigned* px, int capacity_px, const OvlPopup* p, float scale, int header, int* w, int* h, int* header_h);
// How far the popup is unfolded, 0..1, elapsed_ms after it was opened and kept fully open for hold_ms: eases open in OVL_POPUP_UNFOLD_MS, closes in OVL_POPUP_FOLD_MS, then 0.
float ovl_popup_reveal(unsigned elapsed_ms, unsigned hold_ms);
// The same curves for the full card's part below the simple card (F7): open = 1 unfolds it (0 -> 1 in OVL_POPUP_UNFOLD_MS, then stays), open = 0 folds it back (1 -> 0 in OVL_POPUP_FOLD_MS).
float ovl_detail_reveal(unsigned elapsed_ms, int open);
// The elapsed time at which that curve is at `reveal`: a change of direction half way carries on from where the card is.
unsigned ovl_detail_elapsed(float reveal, int open);

// ---- the full card (OVL_MODE_FULL): the simple card, the mode's info (the popup's lines, always open) and three small displays below it: the stickmen strip (a short version of the
// panel's hobble meter: the cargo is the physics load, one stickman per thread, how fast they go comes from the frame rate and how hard they strain from the physics share of
// the frame), a bar per logical processor and the last physics steps.
// The background thread renders it like the simple card; only the strip moves, so the loader re-renders it at 10 frames a second and samples the numbers at the usual interval.
#define OVL_STEP_PAR   1            // ParCtl.hist flags (PC_FLAG_*): the step ran in parallel
#define OVL_STEP_SMALL 2            // too little work, ran serially
#define OVL_STEP_OFF   3            // hook off: the original serial code
#define OVL_FULL_STEPS 256          // most steps the chart shows (one bar per designed pixel)
#define OVL_FULL_CPUS  64           // most logical processors the loader samples (one processor group); when bars would be narrower than 2 pixels, neighbours share one

// The strip's smoothed state.  Zero it to start; ovl_haul_step advances it by dt seconds of real time.
typedef struct OvlHaul {
    int primed, cls;                // cls: cargo class 0..5 (with hysteresis)
    double load, share, log_fps;    // smoothed inputs
    double effort;                  // 0 relaxed .. 1 flat out, from the frame rate
    double phase, scroll;           // run cycle (radians), ground scroll (designed pixels)
    double pos;                     // 0..1 across the strip: where the team is (the frame rate)
    double team;                    // stickmen shown, eases towards the thread count
    double strain;                  // 0 relaxed .. 1 at the limit, from the physics share of the frame (60% = flat out): the lean and colour
} OvlHaul;
// fps <= 0: no frames yet (the team stands still).  load_ms: PhysX work per frame as one thread would do it, share: the part of each frame the physics takes (0..1), both < 0 when unknown.
void ovl_haul_step(OvlHaul* h, double dt, double fps, double load_ms, double share, int threads);

// One reading of the SCENE block: a short label (upper-case, at most 15 characters) and its value (at most 23).  Rows are laid out in two columns, at most OVL_SCENE_MAX of them.
#define OVL_SCENE_MAX 24
typedef struct OvlSceneStat { char label[16]; char value[24]; } OvlSceneStat;

typedef struct OvlFull {
    OvlInfo in;                     // what the simple card shows
    OvlPopup mode;                  // the mode info lines
    const float* cpu; int cpu_n;    // load of every logical processor 0..1; cpu_n 0 = unknown
    const float* step_ms; const unsigned char* step_flags; int step_n;   // the last physics steps, oldest first (OVL_STEP_*)
    const OvlHaul* haul;            // NULL: the strip shows nothing moving
    int threads;                    // stickmen wanted (1 when the hook is off)
    int workers;                    // of them, the threads that took part in the recent steps (the rest hold the rope without pulling); 0 = all of them
    double load_ms;                 // as for ovl_haul_step (the caption names the cargo)
    const OvlSceneStat* scene; int scene_n;   // optional SCENE block under the step chart (the mini-game fills it from its physics state); NULL / 0: no block, the card is as before
    double step_hz;                 // the step rate the chart's dashed budget line stands for (the mini-game's changes with its load); 0 = 60
} OvlFull;
// Sizing and rendering work like ovl_render_simple; the width is the simple card's.  The height depends on the number of mode lines.
int ovl_render_full(unsigned* px, int capacity_px, const OvlFull* f, float scale, int* w, int* h);

// Releases the glyph cache.
void ovl_free(void);

#endif
