// par_ctl.h - live control / statistics block shared between the loader (inside the game) and UnhobbleX.exe.
// Named file mapping "PhysXParCtl_<pid>" (32 KB, version 4: Mode 3 capabilities and timing).  The loader owns the statistics, the UI owns the control fields; everything is plain
// 32-bit ints/floats at fixed offsets (UnhobbleX.cs reads them by offset - keep both in sync, bump `version` on layout changes).
#ifndef PAR_CTL_H
#define PAR_CTL_H
#include <windows.h>
#include <stddef.h>
#include "par_shortcuts.h"
#include "par_overlay_state.h"

#define PARCTL_MAGIC     0x43505850u        // 'PXPC'
#define PARCTL_VERSION   4
// fps_state bit7: shortcuts.txt is supported (no shared-block layout change).
#define PC_EFFECTS_SCHEMA 1
#define PARCTL_HIST      512
#define PARCTL_FRAMES    2048
#define PARCTL_SIZE      32768

#define PC_GAME_NONE     0
#define PC_GAME_METRO    1
#define PC_GAME_BL2      2
#define PC_GAME_ARKHAM   3
#define PC_GAME_MIRRORS  4
#define PC_GAME_CRYO     5
#define PC_GAME_MAFIA    6
#define PC_GAME_ARKHAM_CITY 7     // Batman: Arkham City (par_bl2.c collision and SPH)
#define PC_GAME_CM2      8        // Crazy Machines 2 (PhysX 2.7.5.22: exact fluid helpers, par_275.c)

#define PC_FLAG_PAR      1                  // step ran in parallel
#define PC_FLAG_SMALL    2                  // hook on, but too little work: ran serially
#define PC_FLAG_OFF      3                  // hook switched off: original serial code

#define PC_EFFECT_CAP_SPRITES       0x0001u
#define PC_EFFECT_CAP_GOO           0x0002u
#define PC_EFFECT_CAP_ADAPTIVE      0x0004u
#define PC_EFFECT_CAP_CPU_PHYSX     0x0008u
#define PC_EFFECT_CAP_GPU_COMPUTE   0x0010u
#define PC_EFFECT_CAP_GPU_INTEROP   0x0020u
#define PC_EFFECT_CAP_ACTIONS       0x0040u
#define PC_EFFECT_CAP_CLOTH         0x0080u
#define PC_EFFECT_PERF_CPU          0x0001u
#define PC_EFFECT_PERF_GPU_SIM      0x0002u
#define PC_EFFECT_PERF_GPU_RENDER   0x0004u
#define PC_EFFECT_PERF_LIVE_COUNTS  0x0008u
#define PC_EFFECT_BACKEND_NONE      0u
#define PC_EFFECT_BACKEND_CPU       1u
#define PC_EFFECT_BACKEND_GPU       2u
#define PC_EFFECT_BACKEND_HYBRID    3u

// ParCtl.physx_processor (0x13C): what the core chose when the game created the SDK.  The NVIDIA Control Panel setting (Configure Surround, PhysX) decides it; only a
// developer test (PXPAR_PHYSX_PROCESSOR=cpu) makes the loader add NX_SDKF_NO_HARDWARE to the game's SDK descriptor, for that process.
#define PC_PROC_CPU         0u
#define PC_PROC_GPU         1u
#define PC_PROC_KNOWN       0x100u           // the SDK exists and was asked
#define PC_PROC_REQ_AUTO    0u               // request (bits 4-5): leave it to the NVIDIA setting
#define PC_PROC_REQ_CPU     1u
#define PC_PROC_REQ_GPU     2u

// ParCtl.overlay_mode / overlay_status (0xB8 / 0xBC), ParCtl.overlay_pos (0x138) and the PC_OVL_* codes: par_overlay_state.h

typedef struct ParHist { float ms; unsigned flags; } ParHist;
// The original bit 0 remains readable by v4 clients. Bit 31 marks per-frame mode metadata.
#define PC_FRAME_MODE_INFO 0x80000000u
typedef struct ParFrame { float ms; unsigned t_ms; unsigned flags; } ParFrame;   // bit0 enabled, bits1-3 requested mode (4 = GPU), bits4-5 effects_status, bits8-13 threads

typedef struct ParCtl {
    unsigned magic, version, game, hook_ok, pid, heartbeat;                         // 0x00
    int enabled, threads, min_us, target_us, split_min, max_k, log_stats, pad0;     // 0x18  (UI -> loader)
    int max_threads, hw_threads;                                                    // 0x38
    unsigned calls_par, calls_small, calls_busy, calls_off;                         // 0x40
    unsigned fluids_sph, fluids_nopi, fluids_other, fluids_hw;                      // 0x50
    unsigned last_packets, last_particles, last_tasks, last_woken;                  // 0x60
    float last_wall_ms, last_work_ms, last_maxthr_ms, last_pred_ms;                 // 0x70
    float avg_par_ms, avg_off_ms, avg_small_ms, avg_speedup;                        // 0x80
    float avg_eff, peak_work_ms, peak_wall_ms;                                     // 0x90
    unsigned last_kind; // 0x9C (formerly reserved): 0 fluid packets, 1 cloth objects
    unsigned hist_total;                                                            // 0xA0
    unsigned cloth_single, cloth_below, cloth_unsup, cloth_shared, cloth_noscale;   // 0xA4 (formerly reserved): why a cloth step stayed serial; parallel steps that shared the workers with another system
    unsigned overlay_mode;                                                          // 0xB8  (UI <-> loader, both may write it) in-game overlay: 0 off, 1 simple (par_overlay.h OVL_MODE_*)
    unsigned overlay_status;                                                        // 0xBC  (loader -> UI) PC_OVL_SUPPORTED | PC_OVL_*; 0 = a loader from before the overlay existed
    unsigned fluid_peak_particles, fluid_observations, workload_stats_version;    // 0xC0: BL2 read-only workload counters, including serial/OFF steps
    unsigned effects_mode, effects_status; // 0xCC/0xD0: request original/enhanced (Pro Max: effects_promax); SDK bridge 0 absent, 1 ready, 2 active, 3 failed
    float effects_multiplier; // 0xD4: applied cosmetic emission multiplier (SDK -> panel)
    unsigned effects_schema, effects_backend, effects_caps, effects_active_caps, effects_perf_flags; // 0xD8: versioned Mode 3 telemetry/capability handshake
    float effects_controller_ms, effects_apply_ms, effects_discover_ms, effects_gpu_sim_ms, effects_gpu_render_ms; // 0xEC: 0 means unavailable unless its perf bit is set
    unsigned effects_sprite_modules, effects_goo_lods, effects_batch_emitters, effects_parameter_writes; // 0x100: counts, not live-particle counts
    float effects_smoothed_frame_ms; // 0x110: adaptive controller input; zero when no valid samples exist
    unsigned bl2_adaptive_mode, bl2_adaptive_schema; // 0x114: UI request 0 maximum / 1 Adaptive 60 (entering Enhanced sets 1, Pro Max 0); native schema 1
    float bl2_adaptive_quality; // 0x11C: 0..2, standard Mode 3 = 1, richer sampled goo above 1
    unsigned bl2_adaptive_limit; // 0x120: current per-goo-pool particle ceiling
    float bl2_adaptive_frame_ms; // 0x124: smoothed frame-time input (0 unavailable)
    unsigned bl2_adaptive_removed; // 0x128: cumulative early oldest-particle removals
    unsigned sound_schema, sound_muted; // 0x12C/0x130: schema 1 = loader owns all mode cues; UI request 0 audible / 1 mute
    unsigned effects_promax; // 0x134: UI request, read only with enabled and effects_mode == 1: 0 Enhanced, 1 Pro Max (gameplay-changing extras: flight, no-clip, maximum effects)
    unsigned overlay_pos; // 0x138: (UI <-> loader, both may write it) where the in-game overlay sits: PC_OVL_POS_SET | y << 16 | x, permille of the room on each axis (par_overlay_state.h); 0 = a loader without it
    unsigned physx_processor; // 0x13C: (loader -> UI) PC_PROC_KNOWN | request << 4 | actual: which processor the PhysX SDK got at creation (NxPhysicsSDK::getHWVersion); 0 = a loader without it
    // 0x140: the UnhobbleX+ / Max effort budget (Arkham and Mafia II cloth, Borderlands 2 goo).  budget_schema (loader -> UI): 1 = these fields are read.  UI -> loader:
    // budget_mode 0 adaptive toward budget_fps (0 = 60), 1 fixed at budget_fixed percent of the authored cloth iterations (0 = 70; 40..100).  budget_bench: a benchmark's
    // lock, written by the panel's Benchmarks page while it records: nonzero = fixed at that percent whatever budget_mode says (Borderlands 2: maximum particles,
    // no adaptation), so every PC does the same physics work.  Borderlands 2's own adaptive switch stays bl2_adaptive_mode.
    unsigned budget_schema, budget_mode, budget_fixed, budget_fps, budget_bench;
    volatile unsigned benchmark_mode_lock;                                          // 0x154  inhibit manual mode changes while the panel records a fixed-mode run
    unsigned char reserved[0x200 - 0x158];
    ParHist hist[PARCTL_HIST];                                                      // 0x200 .. 0x1200
    char dir[260];                                                                  // 0x1200  directory of the loader (for "save as default")
    unsigned char reserved2[0x1400 - 0x1200 - 260];
    unsigned fps_src, frames_total, clock_ms, fps_state;                            // 0x1400  state bit0: Direct3D 9 Present hooked, bit1: DXGI Present hooked, bit2: a hook attempt failed, bit3: par_nofps.txt, bit4: par_nokeys.txt (in-game hotkeys off), bit5: native F7, bit6: F7 on/off + F8 full; see par_fps.c
    ParFrame frames[PARCTL_FRAMES];                                                 // 0x1410  ring of frame times (Present to Present)
} ParCtl;

extern ParCtl* g_ctl;                       // never NULL after par_ctl_init (private block if the mapping fails)
static __inline int par_ctl_offers_promax(unsigned game) { return game == PC_GAME_MIRRORS || game == PC_GAME_BL2; }   // games with a Pro Max step above Enhanced (tools/UnhobbleX/Modes.cs OffersProMax)
static __inline int par_ctl_offers_enhanced(const ParCtl* c)     // as the panel's ModeView.OffersEnhanced: some games only while their effects bridge is ready or active
{
    return c->game == PC_GAME_BL2 || c->game == PC_GAME_MIRRORS ||
           ((c->game == PC_GAME_MAFIA || c->game == PC_GAME_METRO || c->game == PC_GAME_ARKHAM || c->game == PC_GAME_ARKHAM_CITY || c->game == PC_GAME_CRYO) && (c->effects_status == 1 || c->effects_status == 2));
}
// The cloth effort budget in force: a fixed percent (40..100), or 0 = adaptive toward par_budget_fps.  A benchmark's lock wins over the panel's choice.
static __inline unsigned par_budget_fixed(const ParCtl* c)
{
    unsigned p = c->budget_bench ? c->budget_bench : c->budget_mode == 1 ? (c->budget_fixed ? c->budget_fixed : 70) : 0;
    return p == 0 ? 0 : p < 40 ? 40 : p > 100 ? 100 : p;
}
static __inline unsigned par_budget_fps(const ParCtl* c) { unsigned f = c->budget_fps; return f == 0 ? 60 : f < 30 ? 30 : f > 240 ? 240 : f; }
static __inline int par_ctl_on_gpu(const ParCtl* c) { return (c->physx_processor & PC_PROC_KNOWN) && (c->physx_processor & 3u) == PC_PROC_GPU; }
static __inline int par_ctl_mode_level(const ParCtl* c)          // the selected mode as the panel and the in-game keys read it: -1 no hook, 0 Off, 1 Exact, 2 Enhanced, 3 Pro Max, 4 NVIDIA GPU PhysX
{
    if (par_ctl_on_gpu(c)) return 4;               // (first: on the GPU the core is NVIDIA's current build, which the CPU hook may not know)
    if (!c->hook_ok) return -1;
    if (!c->enabled) return 0;
    if (!par_ctl_offers_enhanced(c) || c->effects_mode != 1) return 1;
    return par_ctl_offers_promax(c->game) && c->effects_promax == 1 ? 3 : 2;
}

void par_ctl_init(int enabled, int threads, int log_stats, const char* dir);
void par_ctl_set_game(unsigned game);       // also sets hook_ok
void par_ctl_push(unsigned flags, double ms);                                   // one stage call (ring buffer + running averages)
void par_ctl_mark_working(void);                                                // first parallel step: unhobblex_working.txt for the panel (par_ctl_push calls it)
void par_ctl_last_parallel(unsigned packets, unsigned particles, unsigned tasks, unsigned woken,
                           double wall_ms, double work_ms, double maxthr_ms, double pred_ms, int threads);
void par_ctl_fluid(unsigned method, unsigned flags);                            // createFluid statistics
int par_ctl_frame(unsigned key);                                               // one frame presented (key = present window); called from par_fps.c.  Returns 1 when it was a frame of the game's main window (recorded in the ring)
unsigned par_ctl_now_ms(void);                                               // ms since the control block was created (clock of ParFrame.t_ms)
void par_fps_start(void);                                                       // par_fps.c: background thread that hooks Present

// ---- optional event trace (diagnostics): a second named mapping "PhysXParTrace_<pid>" with a ring of 16-byte events, only created when a file
// "par_trace.txt" exists next to the loader (or PXPAR_TRACE=1).  Header (64 bytes): {magic 'PXTR', version, ring size, 0, LONG count (total events written)}, then the ring
// of 24-byte events {t_us since the control block was created, tid, kind, a, b, 0} (index = count & (size-1)).
#define TR_PRESENT      1      // a = frame number, b = present window key
#define TR_STEP_BEGIN   2      // a = packets, b = particles          (fluid collision stage entered)
#define TR_STEP_END     3      // a = wall microseconds, b = hook enabled
#define TR_STEP_INFO    4      // a = us the physics thread waited for the helpers, b = tasks<<16 | helpers woken, c = max helper wake-up latency us (<<16) | us spent logging
#define TR_SCENE_SIM        5      // NxScene::simulate entered: a = scene index, b = dt (float bits)
#define TR_SCENE_SIM_RET    6      // ... returned
#define TR_SCENE_FETCH      7      // fetchResults entered: a = scene index, b = status | block << 16
#define TR_SCENE_FETCH_RET  8      // ... returned: a = scene index, b = result
#define TR_SCENE_CHECK      9      // checkResults that blocked or returned true: a = scene index, b = status | block << 8 | result << 16
#define TR_CLOTH_SYS        10     // ClothSystem::simulate: a = cloths, b = us, c = total particles
#define TR_CLOTH_INFO       11     // a = largest cloth (particles), b = max solver iterations, c = dt (float bits)
extern volatile int g_trace_on;
void par_trace_init(const char* dir);
void par_trace(unsigned kind, unsigned a, unsigned b);
void par_trace3(unsigned kind, unsigned a, unsigned b, unsigned c);

#endif
