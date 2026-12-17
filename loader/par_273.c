// par_273.c - exact speed-ups for two pure helper functions of the installed PhysX 2.7.3 core (Cryostasis), next to the threaded collision stage.
//
// After the collision stage, the serial rest of the software fluid step (docs/CRYOSTASIS_AUDIT.md) spends most of its time in two helpers:
//   * 0x284680: a 16-bit CRC (CRC-16/CCITT, polynomial 0x1021, initial value 0, MSB first) of the 8 bytes of two 32-bit words, the hash of a particle cell
//     {x,y | z} for the packet hash table. It is computed bit by bit (0x284580, eight branches per byte). Its two callers (0x284745, 0x2847C5) use only `ax`
//     and overwrite ecx/edx before reading them. Replaced by the same CRC from a 256-entry table.
//   * 0x296D36: the statically linked CRT floor(double) (x87: save the control word, set round-down 0x173F, frndint, restore - two fldcw per call; the
//     packet predict / birth stages call it three times per particle). Finite arguments are rounded with SSE4.1 roundsd (round toward -inf, no exception
//     flags), which gives the same value, including -0.0; NaN / infinity, or a CPU without SSE4.1, go to the original.
// Both functions return the same result for every input (checked against the core by minisim/v273_helpers_test.c), so the simulation stays bit for bit
// the same. They follow the panel's switch: with the hook off the original code runs, through a trampoline.
#include <windows.h>
#include <intrin.h>
#include <smmintrin.h>
#include <string.h>
#include <stdlib.h>
#include "par_ctl.h"
#include "par_273.h"

extern void logf_(const char* fmt, ...);

// 2.7.3.50 regions and where they are in 2.7.3.28 (tools/map_273_28.py: identical apart from relocated addresses and call displacements).
typedef struct Region { unsigned lo, hi; unsigned delta; } Region;
static const Region g_28[] = {
    { 0x2627EE, 0x266A70, 0x0EB0 },     // fluid step stages (cell hash, packet, collision driver), particle copy
    { 0x284579, 0x286730, 0xC600 },     // cell-hash CRC, packet lookup / reorder, cell-hash build, neighbour search, SPH passes, collision stage
    { 0x28D1DC, 0x28EDF0, 0xEA60 },     // per-shape collision routine and its shape helpers
    { 0x28EE58, 0x2905B8, 0xE9F0 },     // triangle loop, particle-triangle routine, shape test
    { 0x290B3B, 0x291059, 0xE9F0 },     // memcpy
    { 0x294D6D, 0x29CA09, 0xF490 },     // CRT floor and the control-word helper
};
// 2.7.3.50 addresses and where they are in 2.7.3.57 (PhysX 9.23.1019): the same source recompiled, so every function and call site was found on its own
// (call graph from the fluid stage driver 0x264010 -> 0x207D10, then each function compared instruction by instruction; docs/CRYOSTASIS_AUDIT.md).
typedef struct Addr { unsigned a50, a57; } Addr;
static const Addr g_57[] = {
    { 0x263D60, 0x207A60 }, { 0x263E2A, 0x207B2D },                             // particle copy, its ret 4
    { 0x26403C, 0x207D3C }, { 0x26405E, 0x207D5E }, { 0x2640BB, 0x207DBB },     // calls to the cell-hash build, neighbour search, reorder
    { 0x284580, 0x2091A0 }, { 0x284680, 0x2092C0 }, { 0x284745, 0x209375 },     // bitwise CRC step, cell-hash CRC and its two callers
    { 0x2847A0, 0x2093E0 }, { 0x2847C5, 0x209405 }, { 0x284813, 0x209460 },     // packet lookup, its CRC call, its ret 4
    { 0x284990, 0x2095C0 }, { 0x284A72, 0x209697 }, { 0x284B7A, 0x2097A4 }, { 0x284BCB, 0x2097F7 }, { 0x284C82, 0x2098B3 },   // reorder to packets
    { 0x284C90, 0x2098C0 }, { 0x284D50, 0x209980 }, { 0x284EF0, 0x209B10 }, { 0x284F70, 0x209B90 }, { 0x285020, 0x209C40 },
    { 0x285057, 0x209C77 }, { 0x285074, 0x209C93 },
    { 0x285190, 0x209DB0 }, { 0x2851F4, 0x209E14 }, { 0x2851FA, 0x209E1A }, { 0x285207, 0x209E24 }, { 0x28520F, 0x209E2C },   // cell-hash build
    { 0x285220, 0x209E30 }, { 0x28524F, 0x209E55 }, { 0x285259, 0x209E61 }, { 0x28583A, 0x20A3CC }, { 0x28584A, 0x20A3D9 },   // neighbour search:
    { 0x285858, 0x20A3E6 }, { 0x285864, 0x20A3EF },                             // loop start, body, end check, sar, exit, end
    { 0x2852C2, 0x209EBB }, { 0x2852E9, 0x209EE1 }, { 0x28531F, 0x209F0A }, { 0x285346, 0x209F32 }, { 0x28536D, 0x209F57 },   // its 13 lookups
    { 0x285394, 0x209F7F }, { 0x2853C2, 0x209FAB }, { 0x2853EB, 0x209FCD }, { 0x285419, 0x209FF2 }, { 0x28544A, 0x20A021 },
    { 0x28547D, 0x20A046 }, { 0x2854AF, 0x20A067 }, { 0x2854D6, 0x20A089 },
    { 0x285547, 0x20A0F4 }, { 0x28563D, 0x20A1EF }, { 0x28577A, 0x20A326 },     // its 3 memcpy calls
    { 0x28552B, 0x20A0D8 }, { 0x285556, 0x20A103 }, { 0x285621, 0x20A1D3 }, { 0x28564C, 0x20A1FE }, { 0x28575E, 0x20A30A }, { 0x285789, 0x20A335 },
    { 0x286010, 0x20AB40 }, { 0x286100, 0x20AC30 }, { 0x286360, 0x20AEA0 },     // SPH density, force, integration passes
    { 0x286496, 0x20AFD6 }, { 0x28649D, 0x20AFDD }, { 0x2864A6, 0x20AFE6 },     // and their calls in the dynamics 0x286480 -> 0x20AFC0
    { 0x28D310, 0x20B300 }, { 0x28E160, 0x20C110 }, { 0x28E9AD, 0x20C8B9 }, { 0x28E9C3, 0x20C8CE }, { 0x28E9D8, 0x20C8E4 },   // shape loop
    { 0x28EB83, 0x20CA6C }, { 0x28F080, 0x20CB90 }, { 0x28F8C0, 0x20D2C0 }, { 0x28FB10, 0x20D500 },     // triangle loop, shape test
    { 0x290BA0, 0x2886D0 }, { 0x296D36, 0x28E4BD }, { 0x298D2A, 0x290476 },     // memcpy, CRT floor, its control-word helper
};
static int g_build = PAR_273_50;
void par_273_set_build(int build) { g_build = build; }
int par_273_build(void) { return g_build; }
unsigned par_273_rva(unsigned rva)
{
    if (g_build == PAR_273_50) return rva;
    if (g_build == PAR_273_57) { for (unsigned i = 0; i < sizeof(g_57) / sizeof(g_57[0]); ++i) if (g_57[i].a50 == rva) return g_57[i].a57; return 0; }
    for (unsigned i = 0; i < sizeof(g_28) / sizeof(g_28[0]); ++i) if (rva >= g_28[i].lo && rva < g_28[i].hi) return rva + g_28[i].delta;
    return 0;
}
extern void par_273_nbr_install(unsigned char* base, const char* dir);
extern void par_273_dyn_install(unsigned char* base, const char* dir);
extern void par_273_coll_install(unsigned char* base, const char* dir);

#define RVA_CRC    R273(0x284680)
#define RVA_CRCBIT R273(0x284580)
#define RVA_FLOOR  R273(0x296D36)
#define RVA_CTRLFP R273(0x298D2A)

typedef unsigned (__cdecl *crc_fn)(unsigned, unsigned);
typedef double   (__cdecl *floor_fn)(double);
static crc_fn   g_crc_orig;
static floor_fn g_floor_orig;
static unsigned short g_tab[256];
static int g_sse41;

static unsigned __cdecl crc_fast(unsigned a, unsigned b)
{
    if (!g_ctl->enabled) return g_crc_orig(a, b);
    unsigned c = 0;
    c = ((c << 8) ^ g_tab[((c >> 8) ^ (a >> 24)) & 0xFF]) & 0xFFFF;
    c = ((c << 8) ^ g_tab[((c >> 8) ^ (a >> 16)) & 0xFF]) & 0xFFFF;
    c = ((c << 8) ^ g_tab[((c >> 8) ^ (a >> 8)) & 0xFF]) & 0xFFFF;
    c = ((c << 8) ^ g_tab[((c >> 8) ^ a) & 0xFF]) & 0xFFFF;
    c = ((c << 8) ^ g_tab[((c >> 8) ^ (b >> 24)) & 0xFF]) & 0xFFFF;
    c = ((c << 8) ^ g_tab[((c >> 8) ^ (b >> 16)) & 0xFF]) & 0xFFFF;
    c = ((c << 8) ^ g_tab[((c >> 8) ^ (b >> 8)) & 0xFF]) & 0xFFFF;
    c = ((c << 8) ^ g_tab[((c >> 8) ^ b) & 0xFF]) & 0xFFFF;
    return c;
}

static double __cdecl floor_fast(double x)
{
    unsigned long long bits; memcpy(&bits, &x, 8);
    if (!g_ctl->enabled || !g_sse41 || ((bits >> 52) & 0x7FF) == 0x7FF) return g_floor_orig(x);
    __m128d v = _mm_set_sd(x);
    return _mm_cvtsd_f64(_mm_round_sd(v, v, _MM_FROUND_TO_NEG_INF | _MM_FROUND_NO_EXC));
}

// Detour the function at `f` (its first `steal` bytes must be whole, position-independent instructions) to `to`; returns the trampoline.
static void* detour(unsigned char* f, int steal, void* to)
{
    unsigned char* t = (unsigned char*)VirtualAlloc(NULL, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!t) return NULL;
    memcpy(t, f, steal); t[steal] = 0xE9; *(int*)(t + steal + 1) = (int)((f + steal) - (t + steal + 5));
    FlushInstructionCache(GetCurrentProcess(), t, 32);
    DWORD old;
    if (!VirtualProtect(f, steal, PAGE_EXECUTE_READWRITE, &old)) { VirtualFree(t, 0, MEM_RELEASE); return NULL; }
    unsigned char p[8]; memcpy(p, f, steal);
    p[0] = 0xE9; *(int*)(p + 1) = (int)((unsigned char*)to - (f + 5)); for (int i = 5; i < steal; ++i) p[i] = 0x90;
    memcpy(f, p, steal);
    VirtualProtect(f, steal, old, &old); FlushInstructionCache(GetCurrentProcess(), f, steal);
    return t;
}

static int call_to(unsigned char* base, unsigned site, unsigned target) { return base[site] == 0xE8 && site + 5 + *(int*)(base + site + 1) == target; }

// Mode 3 (UnhobbleX+, internally Enhanced): approximations that keep the look of the water but change the simulation (par_273_nbr.c). Offered once the
// hooks are in (effects_status 1 = ready, 2 = active); an empty par_nocryomode3.txt next to the loader withholds it.
static int g_m3_ok;
int par_273_mode3(void)                 // read-only: called from the collision workers for every shape element (a write here cost 22% of collision time)
{
    return g_m3_ok && g_ctl->enabled && g_ctl->effects_mode == 1;
}
void par_273_mode3_status(void)         // once per fluid step (par_273_nbr.c): effects_status 1 ready / 2 active, written only when it changes
{
    if (!g_m3_ok) return;
    unsigned st = par_273_mode3() ? 2u : 1u;
    if (g_ctl->effects_status != st) g_ctl->effects_status = st;
}

// Track births by native particle ID. PhysX's own priority heap sorts by expiry time, which can evict a
// short-lived newborn before an older particle. The ID map lets us feed the true oldest live IDs into
// the core's normal deletion batch, so it publishes deletions and reclaims IDs itself.
#define NO_PARTICLE 0xffffu
#define CRYO_CULL_BATCH 2048
typedef struct ParticleAgeLink { unsigned short prev, next; } ParticleAgeLink;
typedef struct FluidBirthOrder {
    struct FluidBirthOrder* next;
    void* fluid;
    unsigned capacity;
    unsigned short first, last;
    int reported;
    ParticleAgeLink links[1];
} FluidBirthOrder;

typedef struct ParticleDeleteData {
    unsigned force_mode, count;
    const float* forces;
    const unsigned* flags;
    const unsigned* ids;
    unsigned force_stride, flag_stride, id_stride;
} ParticleDeleteData;

typedef void (__fastcall *cryo_birth_fn)(void*, void*, unsigned char*, unsigned, int);
typedef void (__fastcall *cryo_update_fn)(void*, void*, void*, void*);
typedef void (__fastcall *cryo_destroy_fn)(void*, void*);
typedef void (__fastcall *cryo_delete_fn)(void*, void*, const ParticleDeleteData*);
typedef unsigned short (__fastcall *cryo_count_fn)(void*, void*);
static cryo_birth_fn g_cryo_birth;
static cryo_update_fn g_cryo_update;
static cryo_destroy_fn g_cryo_destroy;
static cryo_delete_fn g_cryo_delete;
static cryo_count_fn g_cryo_count;
static SRWLOCK g_birth_lock = SRWLOCK_INIT;
static FluidBirthOrder* g_birth_orders;
static unsigned g_particle_budget = 12000;
static int g_budget_ready;

static FluidBirthOrder** find_birth_order(void* fluid)
{
    FluidBirthOrder** slot = &g_birth_orders;
    while (*slot && (*slot)->fluid != fluid) slot = &(*slot)->next;
    return slot;
}

static void unlink_birth(FluidBirthOrder* order, unsigned short id)
{
    ParticleAgeLink* link = &order->links[id];
    if (link->prev != NO_PARTICLE) order->links[link->prev].next = link->next;
    else order->first = link->next;
    if (link->next != NO_PARTICLE) order->links[link->next].prev = link->prev;
    else order->last = link->prev;
    link->prev = link->next = NO_PARTICLE;
}

static void __fastcall cryo_birth_hook(void* fluid, void* edx, unsigned char* particles, unsigned count, int assign_ids)
{
    g_cryo_birth(fluid, NULL, particles, count, assign_ids);
    if (!g_budget_ready || !count) return;
    unsigned char* fl = fluid;
    unsigned capacity = *(unsigned*)(fl + 0xE4);
    if (capacity <= g_particle_budget || capacity > NO_PARTICLE || !*(void**)(fl + 0x98) ||
        (*(unsigned*)(fl + 0xF0) & 0x10)) return;  // NX_FF_HARDWARE

    AcquireSRWLockExclusive(&g_birth_lock);
    FluidBirthOrder** slot = find_birth_order(fluid);
    FluidBirthOrder* order = *slot;
    if (order && order->capacity != capacity) {
        *slot = order->next;
        free(order);
        order = NULL;
    }
    if (!order) {
        order = malloc(sizeof(*order) + (capacity - 1) * sizeof(order->links[0]));
        if (order) {
            order->next = *slot;
            order->fluid = fluid;
            order->capacity = capacity;
            order->first = order->last = NO_PARTICLE;
            order->reported = 0;
            memset(order->links, 0xff, capacity * sizeof(order->links[0]));
            *slot = order;
        }
    }
    if (order) for (unsigned i = 0; i < count; ++i) {
        unsigned short id = *(unsigned short*)(particles + i * 0x40 + 0x1C);
        if (id >= capacity) continue;
        ParticleAgeLink* link = &order->links[id];
        if (order->first == id || link->prev != NO_PARTICLE) {
            if (!assign_ids) continue;
            unlink_birth(order, id);   // the core reused this ID for a new particle
        }
        link->prev = order->last;
        if (order->last != NO_PARTICLE) order->links[order->last].next = id;
        else order->first = id;
        order->last = id;
    }
    ReleaseSRWLockExclusive(&g_birth_lock);
}

static void trim_old_particles(unsigned char* fl, unsigned live)
{
    unsigned short** map = *(unsigned short***)(fl + 0x98);
    if (!map || !*map) return;
    unsigned ids[CRYO_CULL_BATCH], flags[CRYO_CULL_BATCH], count = 0;
    unsigned excess = live - g_particle_budget;
    unsigned wanted = excess < CRYO_CULL_BATCH ? excess : CRYO_CULL_BATCH;
    unsigned active = g_cryo_count(fl, NULL);
    int report = 0;
    if (!active) return;

    AcquireSRWLockExclusive(&g_birth_lock);
    FluidBirthOrder* order = *find_birth_order(fl);
    if (order) for (unsigned short id = order->first; id != NO_PARTICLE && count < wanted;) {
        unsigned short next = order->links[id].next;
        unsigned index = (*map)[id];
        if (index == NO_PARTICLE) unlink_birth(order, id);
        else if (index < active) {      // the core applies these updates to particles already in the solver
            ids[count] = id;
            flags[count++] = 1;         // NX_FP_DELETE
        }
        id = next;
    }
    if (count && !order->reported) { order->reported = 1; report = 1; }
    ReleaseSRWLockExclusive(&g_birth_lock);
    if (count) {
        ParticleDeleteData deletions = { 0, count, NULL, flags, ids, 0, sizeof(flags[0]), sizeof(ids[0]) };
        g_cryo_delete(fl, NULL, &deletions);
        if (report) logf_("par/273: Mode 3 particle budget: fluid %p has %u particles, targeting %u, queued %u oldest for deletion",
                          fl, live, g_particle_budget, count);
    }
}

static void __fastcall cryo_update_hook(void* fluid, void* edx, void* a, void* b)
{
    if (g_budget_ready && par_273_mode3()) {
        unsigned char* fl = fluid;
        unsigned live = *(unsigned*)(fl + 0x3C);
        if (live > g_particle_budget && !(*(unsigned*)(fl + 0xF0) & 0x10)) trim_old_particles(fl, live);
    }
    g_cryo_update(fluid, NULL, a, b);
}

static void __fastcall cryo_destroy_hook(void* fluid, void* edx)
{
    AcquireSRWLockExclusive(&g_birth_lock);
    FluidBirthOrder** slot = find_birth_order(fluid);
    FluidBirthOrder* order = *slot;
    if (order) *slot = order->next;
    ReleaseSRWLockExclusive(&g_birth_lock);
    free(order);
    g_cryo_destroy(fluid, NULL);
}

static void cryo_budget_install(unsigned char* base)
{
    char path[MAX_PATH * 2], value[24] = "";
    wsprintfA(path, "%spar_cryo3_particles.txt", g_ctl->dir);
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f != INVALID_HANDLE_VALUE) {
        DWORD got = 0;
        ReadFile(f, value, sizeof(value) - 1, &got, NULL);
        CloseHandle(f);
    } else GetEnvironmentVariableA("PXPAR_CRYO3_PARTICLES", value, sizeof(value));
    if (value[0]) {
        char* end;
        unsigned long n = strtoul(value, &end, 10);
        if (end != value && (n == 0 || (n >= 256 && n < NO_PARTICLE))) g_particle_budget = (unsigned)n;
    }
    if (!g_particle_budget) return;

    // NfFluid::initNewParticles, update, destructor, updateParticles and solver particle count.
    static const struct { unsigned birth, update, destroy, flags, count; } rvas[] = {
        { 0x1E6830, 0x1E7670, 0x1E62E0, 0x1E5530, 0x1E57C0 },
        { 0x1E6200, 0x1E7040, 0x1E5C90, 0x1E4F10, 0x1E5170 },
        { 0x1DBD50, 0x1DCC70, 0x1DB7D0, 0x1DAA80, 0x1DACE0 }
    };
    int build = par_273_build(), b57 = build == PAR_273_57;
    unsigned char* birth = base + rvas[build].birth;
    unsigned char* update = base + rvas[build].update;
    unsigned char* destroy = base + rvas[build].destroy;
    unsigned char* flags = base + rvas[build].flags;
    unsigned char* count = base + rvas[build].count;
    static const unsigned char birth_old[] = { 0x51, 0x8B, 0x44, 0x24, 0x0C, 0x53 };
    static const unsigned char birth_57[] = { 0x55, 0x8B, 0xEC, 0x8B, 0x45, 0x0C };
    static const unsigned char prologue_old[] = { 0x6A, 0xFF, 0x68 };
    static const unsigned char prologue_57[] = { 0x55, 0x8B, 0xEC, 0x6A, 0xFF };
    static const unsigned char flags_old[] = { 0x56, 0x57, 0x8B, 0x7C, 0x24, 0x0C, 0x83, 0x7F, 0x10, 0x00 };
    static const unsigned char flags_57[] = { 0x55, 0x8B, 0xEC, 0x56, 0x57, 0x8B, 0x7D, 0x08, 0x83, 0x7F, 0x10, 0x00 };
    static const unsigned char count_sig[] = { 0x83, 0xB9, 0x0C, 0x01, 0x00, 0x00, 0x00, 0x74, 0x0D,
        0x8B, 0x89, 0x0C, 0x01, 0x00, 0x00, 0x8B, 0x01, 0x8B, 0x50, 0x14, 0xFF, 0xE2 };
    const unsigned char* prologue = b57 ? prologue_57 : prologue_old;
    size_t n = b57 ? sizeof(prologue_57) : sizeof(prologue_old);
    if (memcmp(birth, b57 ? birth_57 : birth_old, sizeof(birth_old)) ||
        memcmp(update, prologue, n) || memcmp(destroy, prologue, n) || memcmp(count, count_sig, sizeof(count_sig)) ||
        memcmp(flags, b57 ? flags_57 : flags_old, b57 ? sizeof(flags_57) : sizeof(flags_old))) {
        logf_("par/273: Mode 3 particle budget off (fluid signatures do not match)");
        return;
    }
    g_cryo_delete = (cryo_delete_fn)flags;
    g_cryo_count = (cryo_count_fn)count;
    g_cryo_birth = (cryo_birth_fn)detour(birth, sizeof(birth_old), cryo_birth_hook);
    g_cryo_update = (cryo_update_fn)detour(update, b57 ? 5 : 7, cryo_update_hook);
    g_cryo_destroy = (cryo_destroy_fn)detour(destroy, b57 ? 5 : 7, cryo_destroy_hook);
    g_budget_ready = g_cryo_birth && g_cryo_update && g_cryo_destroy;
    if (g_budget_ready) logf_("par/273: Mode 3 particle budget ready (%u per fluid, oldest birth first)", g_particle_budget);
    else logf_("par/273: Mode 3 particle budget off (could not install fluid hooks)");
}

// ---- Mode 3: one fluid step per frame.  The demo calls NxScene::simulate with its frame time (about 22 ms in the heavy part, 30-45 ms later) on a
// fixed 1/60 s timestep with at most 2 substeps, so every stage of the fluid step runs about 1.3-2 times per frame.  In Mode 3 the scene gets a
// variable timestep of at most g_m3_step (one step of the frame time, split only above it); leaving Mode 3 restores the game's own timing.  The
// change is made through NxScene::setTiming right before simulate, on the game's thread (slots of the 2.7.3 scene: setTiming 64, getTiming 65,
// simulate 122).  par_cryo3_step.txt (seconds, 0 = off) or PXPAR_CRYO3_STEP sets the limit; default off.  Measured in the demo: the
// fluid still took 1.1-1.3 steps per frame with the scene on one variable step per frame: its own timing is elsewhere (open).
extern void* par_sdk(void);
typedef void (__fastcall *sim27_fn)(void*, void*, float);
typedef void (__fastcall *settiming27_fn)(void*, void*, float, unsigned, int);
typedef void (__fastcall *gettiming27_fn)(void*, void*, float*, unsigned*, int*, unsigned*);
static sim27_fn g_sim27; static float g_m3_step = 0; static int g_tm_done, g_tm_on;   // off by default: the fluid keeps its own fixed 1/60 s substeps (2026-11-16), so only the rigid bodies changed
static float g_tm_ts; static unsigned g_tm_it; static int g_tm_method; static unsigned long g_tm_switches;
static unsigned long g_tm_resets;
static void __fastcall sim27_hook(void* scene, void* edx, float dt)
{
    void** vt = *(void***)scene;
    int want = g_m3_step > 0 && par_273_mode3();
    if (want) {                             // the game sets its timing again now and then: check before every step, keep its latest values for the way back
        float ts; unsigned it, sub; int m; ((gettiming27_fn)vt[65])(scene, NULL, &ts, &it, &m, &sub);
        if (m != 1 || ts != g_m3_step) {
            g_tm_ts = ts; g_tm_it = it; g_tm_method = m;
            ((settiming27_fn)vt[64])(scene, NULL, g_m3_step, it < 2 ? 2 : it, 1 /* NX_TIMESTEP_VARIABLE */);
            if (g_tm_on && ++g_tm_resets % 500 == 1) logf_("par/273: the game reset the timestep %lu times (to %.4f s, method %d)", g_tm_resets, ts, m);
        }
    } else if (g_tm_on) ((settiming27_fn)vt[64])(scene, NULL, g_tm_ts, g_tm_it, g_tm_method);
    if (want != g_tm_on) {
        g_tm_on = want; ++g_tm_switches;
        logf_("par/273: Mode 3 timestep %s (game: %.4f s fixed=%d, %u substeps at most; the game had reset it %lu times)", want ? "on: one variable step per frame" : "off: the game's own timing restored",
              g_tm_ts, g_tm_method == 0, g_tm_it, g_tm_resets);
    }
    g_sim27(scene, edx, dt);
}
static int in_core(void* p) { HMODULE m = NULL; char n[MAX_PATH]; if (!GetModuleHandleExA(6, (LPCSTR)p, &m) || !GetModuleFileNameA(m, n, MAX_PATH)) return 0;
                              size_t l = strlen(n); return l >= 13 && !_stricmp(n + l - 13, "PhysXCore.dll"); }
void par_273_timing_poll(void)          // par_fps.c, every 100 ms: hooks simulate once the game's scene exists
{
    if (g_tm_done || !g_m3_ok || g_ctl->game != PC_GAME_CRYO) return;
    void* sdk = par_sdk(); if (!sdk) return;
    __try {
        void** svt = *(void***)sdk;
        unsigned n = ((unsigned (__fastcall*)(void*, void*))svt[6])(sdk, NULL); if (n == 0 || n > 64) return;
        void* sc = ((void* (__fastcall*)(void*, void*, unsigned))svt[7])(sdk, NULL, 0); if (!sc) return;
        void** vt = *(void***)sc; g_tm_done = 1;
        if (g_m3_step <= 0) { logf_("par/273: Mode 3 timestep off (par_cryo3_step.txt 0)"); return; }
        if (!in_core(vt[64]) || !in_core(vt[65]) || !vt[122]) {   /* simulate may already be wrapped by par_prof.c: chained either way */ logf_("par/273: Mode 3 timestep: scene slots not in PhysXCore - off"); return; }
        DWORD old; if (!VirtualProtect(&vt[122], 4, PAGE_READWRITE, &old)) return;
        g_sim27 = (sim27_fn)vt[122]; vt[122] = (void*)sim27_hook; VirtualProtect(&vt[122], 4, old, &old);
        logf_("par/273: Mode 3 timestep ready (variable, at most %.4f s per step)", g_m3_step);
    } __except (EXCEPTION_EXECUTE_HANDLER) { g_tm_done = 1; logf_("par/273: Mode 3 timestep: exception %08lX while locating the scene - off", GetExceptionCode()); }
}

// ---- Mode 3: every fluid stepped every other frame, with twice the timestep (par_cryo3_half.txt or PXPAR_CRYO3_HALF=1; off by default).  The scene's
// loop over its fluids (2.7.3.50 0x1AE26B, .28 0x1ADC0B: `mov ecx,[esp+24h] / mov esi,[ebx] / mov edx,[ebp+8] / push ecx / push edx / mov ecx,esi /
// call <update>`) calls each fluid's update (.50 0x1E7670, .28 0x1E7040; ret 8) once per scene substep.  The update reads the timestep from the scene,
// runs the emitters with it, stores it in the fluid's step parameters ([fluid+118h] +C0h and +28h) and calls the simulation step through the fluid's
// simulation object ([fluid+10Ch], virtual slot 13: `mov ecx,[esi+10Ch] / mov edx,[ecx] / mov edx,[edx+34h] / push / push / call edx`), whose stages
// (collision, neighbours, dynamics, integration) all take the timestep from those parameters.  In Mode 3 the step runs on every other update only, with
// both timestep fields doubled for that call (and put back after): the same simulated time in half the steps.  The update itself (emitters, the fluid's
// clock, the particle buffers the game draws, which keep the last positions in between) runs every frame as before.  Skipping the whole update instead
// crashed the scene loop right after it (2026-11-16), and so did skipping only the step: after each update the scene asks the fluid whether it has
// work pending (.50 0x1E57A0, .28 0x1E5150, right after the update call), collects up to four and waits for them (2 s at most); a step that did not
// run starts nothing, the wait fails and the failure path dereferences a null.  So for a fluid whose step was skipped this frame that question is
// answered "no" (the check's call is redirected too).  That still crashed, a little later in the same scene routine (.28 0x1AE8B2): the scene's handling of
// a fluid step is tied together in more places.  EXPERIMENTAL, CRASHES: do not turn on.  Doubling the timestep without skipping runs fine (a whole
// demo run), so the next try is to run the step every frame but make its stages (collision, hash, neighbours, dynamics, reorder: all hooked already)
// do nothing on the skipped frames.
typedef void (__fastcall *fupd_fn)(void* fluid, void* edx, void* a, void* b);
typedef void (__fastcall *fstep_fn)(void* sim, void* edx, void* a, unsigned flag);
static fupd_fn g_fupd; static fstep_fn g_fstep; static int g_m3_half; static void** g_fstep_slot;
static __declspec(thread) unsigned char* t_fluid; static __declspec(thread) void* t_skipped;
typedef int (__fastcall *fpend_fn)(void* fluid, void* edx);
static fpend_fn g_fpend;
static int __fastcall fpend_hook(void* fl, void* edx) { if (fl && fl == t_skipped) { t_skipped = NULL; return 0; } return g_fpend(fl, NULL); }
#define FH_N 32
static void* volatile g_fh_f[FH_N]; static unsigned g_fh_n[FH_N];
static volatile LONG g_fh_run, g_fh_skip; static DWORD g_fh_log;
static void __fastcall fstep_hook(void* sim, void* edx, void* a, unsigned flag)
{
    unsigned char* fl = t_fluid;
    if (!fl || !par_273_mode3() || *(void**)(fl + 0x10C) != sim) { g_fstep(sim, NULL, a, flag); return; }
    int i = 0;
    while (i < FH_N && g_fh_f[i] != fl) ++i;
    if (i == FH_N) for (i = 0; i < FH_N; ++i) if (!g_fh_f[i] && InterlockedCompareExchangePointer((void* volatile*)&g_fh_f[i], fl, NULL) == NULL) break;
    if (i == FH_N) { g_fstep(sim, NULL, a, flag); return; }           // more fluids than slots: the rest step every frame
    if (g_fh_n[i]++ & 1) { t_skipped = fl; InterlockedIncrement(&g_fh_skip); return; }
    float* p = *(float**)(fl + 0x118); float c0 = p[0xC0 / 4], c28 = p[0x28 / 4];
    p[0xC0 / 4] = 2 * c0; p[0x28 / 4] = 2 * c28;
    g_fstep(sim, NULL, a, flag);
    p[0xC0 / 4] = c0; p[0x28 / 4] = c28;
    InterlockedIncrement(&g_fh_run);
    DWORD now = GetTickCount();
    if (now - g_fh_log > 30000) { g_fh_log = now; logf_("par/273: Mode 3 half-rate fluids: %ld steps at twice the timestep, %ld skipped", g_fh_run, g_fh_skip); }
}
static void __fastcall fupd_hook(void* fl, void* edx, void* a, void* b)
{
    if (!g_fstep && g_m3_half) {                                       // the first update: the simulation object's vtable slot 13 -> fstep_hook
        __try {
            void** vt = **(void****)((unsigned char*)fl + 0x10C);
            if (vt && in_core(vt[13]) && !g_fstep_slot) { DWORD old;
                if (VirtualProtect(&vt[13], 4, PAGE_READWRITE, &old)) { g_fstep = (fstep_fn)vt[13]; vt[13] = (void*)fstep_hook; VirtualProtect(&vt[13], 4, old, &old); g_fstep_slot = &vt[13];
                    logf_("par/273: Mode 3 half-rate fluids: step hooked (slot 13 of the fluid's simulation object -> PhysXCore+%X)", (unsigned)((unsigned char*)g_fstep - (unsigned char*)GetModuleHandleA("PhysXCore.dll"))); } }
        } __except (EXCEPTION_EXECUTE_HANDLER) { }
        if (!g_fstep) { g_m3_half = 0; logf_("par/273: Mode 3 half-rate fluids: could not hook the step - off"); }
    }
    unsigned char* prev = t_fluid; t_fluid = (unsigned char*)fl; t_skipped = NULL;
    g_fupd(fl, NULL, a, b);
    t_fluid = prev;
}
static void half_install(unsigned char* base)
{
    char p[MAX_PATH * 2], v[16] = ""; wsprintfA(p, "%spar_cryo3_half.txt", g_ctl->dir);
    g_m3_half = GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES || (GetEnvironmentVariableA("PXPAR_CRYO3_HALF", v, sizeof(v)) > 0 && atoi(v) != 0);
    if (!g_m3_half) return;
    static const unsigned char sig[] = { 0x8B, 0x4C, 0x24, 0x24, 0x8B, 0x33, 0x8B, 0x55, 0x08, 0x51, 0x52, 0x8B, 0xCE, 0xE8 };
    static const unsigned char stp[] = { 0x8B, 0x8E, 0x0C, 0x01, 0x00, 0x00, 0x8B, 0x11, 0x8B, 0x52, 0x34 };   // the step call
    static const unsigned char dtc[] = { 0x8B, 0x8E, 0x18, 0x01, 0x00, 0x00, 0xD9, 0x99, 0xC0, 0x00, 0x00, 0x00 };   // dt -> [fluid+118h]+C0h
    const IMAGE_NT_HEADERS* nt = (const IMAGE_NT_HEADERS*)(base + ((const IMAGE_DOS_HEADER*)base)->e_lfanew);
    unsigned size = nt->OptionalHeader.SizeOfImage, site = 0, hits = 0;
    const IMAGE_SECTION_HEADER* sh = IMAGE_FIRST_SECTION(nt);
    for (unsigned k = 0; k < nt->FileHeader.NumberOfSections; ++k, ++sh) {
        if (!(sh->Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        unsigned a = sh->VirtualAddress, e = a + sh->Misc.VirtualSize; if (e > size) e = size;
        for (unsigned o = a; o + sizeof(sig) + 4 < e; ++o) if (base[o] == 0x8B && !memcmp(base + o, sig, sizeof(sig))) { site = o + sizeof(sig) - 1; ++hits; }
    }
    unsigned fn = site ? site + 5 + *(int*)(base + site + 1) : 0, nstep = 0, ndt = 0;
    if (hits == 1 && fn < size - 0x900) for (unsigned o = fn; o < fn + 0x900; ++o) { if (!memcmp(base + o, stp, sizeof(stp))) ++nstep; if (!memcmp(base + o, dtc, sizeof(dtc))) ++ndt; }
    // right after the update call: mov ecx,esi / call <pending?> / test al,al / je
    unsigned ps = site + 7, pfn = base[site + 5] == 0x8B && base[site + 6] == 0xCE && base[ps] == 0xE8 && base[ps + 5] == 0x84 && base[ps + 6] == 0xC0 ? ps + 5 + *(int*)(base + ps + 1) : 0;
    if (hits != 1 || nstep != 1 || ndt != 1 || !pfn) { g_m3_half = 0; logf_("par/273: Mode 3 half-rate fluids: the fluid update does not match (%u sites, %u step calls, %u timestep stores, pending check %X) - off", hits, nstep, ndt, pfn); return; }
    g_fupd = (fupd_fn)(base + fn); g_fpend = (fpend_fn)(base + pfn);
    DWORD old; unsigned char* s = base + site;
    VirtualProtect(s, 12, PAGE_EXECUTE_READWRITE, &old);
    *(int*)(s + 1) = (int)((unsigned char*)fupd_hook - (s + 5)); *(int*)(s + 8) = (int)((unsigned char*)fpend_hook - (s + 12));
    VirtualProtect(s, 12, old, &old); FlushInstructionCache(GetCurrentProcess(), s, 12);
    logf_("par/273: Mode 3 half-rate fluids on (update call at %X -> %X; the step is hooked at the first update)", site, fn);
}

// `base` = the 2.7.3 core, already identified by file size + CRC32 in par.c.
// The exact helper replacements on their own, for any core whose cell-hash CRC and CRT floor are this code: the 2.7.3 builds (below) and the 2.7.5.22 core
// of PhysX 9.09.1112 (Crazy Machines 2, par_275.c), which has both functions byte for byte as in 2.7.3.50. `framed` = the 2.7.3.57 form (frame pointers).
// crc / crcbit: the cell-hash CRC and its bitwise step; call1 / call2: the two call sites of the CRC (they use only ax afterwards, so a C replacement
// that clobbers ecx/edx is safe there); floor_ / ctrlfp: the CRT floor and the control-word helper it calls at +0x13.
static int g_helpers_done;
void par_fluid_helpers_install(unsigned char* base, unsigned crc, unsigned crcbit, unsigned call1, unsigned call2, unsigned floor_, unsigned ctrlfp, int framed)
{
    static const unsigned char sig_crc[]   = { 0x51, 0x56, 0x8B, 0x74, 0x24, 0x0C, 0x8B, 0xC6, 0xC1, 0xE8, 0x18, 0x50, 0x8D, 0x4C, 0x24, 0x08 };
    static const unsigned char sig_bit[]   = { 0x8B, 0x44, 0x24, 0x04, 0x33, 0xC9, 0x8A, 0x6C, 0x24, 0x08, 0x31, 0x08 };   // state ^= byte << 8
    static const unsigned char sig_floor[] = { 0x55, 0x8B, 0xEC, 0x51, 0x51, 0x53, 0x56, 0xBE, 0xFF, 0xFF, 0x00, 0x00, 0x56, 0xFF, 0x35 };
    // 2.7.3.57: the same code with a frame pointer (push ebp / mov ebp,esp / push ecx / push esi = 5 whole bytes to take for the detour)
    static const unsigned char sig_crc57[] = { 0x55, 0x8B, 0xEC, 0x51, 0x56, 0x8B, 0x75, 0x08, 0x8B, 0xC6, 0xC1, 0xE8, 0x18, 0x50, 0x8D, 0x4D, 0xFC };
    static const unsigned char sig_bit57[] = { 0x55, 0x8B, 0xEC, 0x0F, 0xB6, 0x4D, 0x0C, 0x8B, 0x45, 0x08, 0xC1, 0xE1, 0x08, 0x31, 0x08 };   // state ^= byte << 8
    if (g_helpers_done) return;
    g_helpers_done = 1;
    int crc_ok = (framed ? !memcmp(base + crc, sig_crc57, sizeof(sig_crc57)) && !memcmp(base + crcbit, sig_bit57, sizeof(sig_bit57)) && *(unsigned*)(base + crcbit + 0x1E) == 0x1021
                         : !memcmp(base + crc, sig_crc, sizeof(sig_crc)) && !memcmp(base + crcbit, sig_bit, sizeof(sig_bit)) && *(unsigned*)(base + crcbit + 0x1B) == 0x1021)
              && call_to(base, call1, crc) && call_to(base, call2, crc);
    int floor_ok = !memcmp(base + floor_, sig_floor, sizeof(sig_floor)) && call_to(base, floor_ + 0x13, ctrlfp)
                && *(unsigned short*)(*(unsigned char**)(base + floor_ + 0x0F)) == 0x173F;              // the control word it loads: round down
    for (unsigned i = 0; i < 256; ++i) {
        unsigned c = i << 8;
        for (int k = 0; k < 8; ++k) c = (c & 0x8000) ? ((c << 1) ^ 0x1021) : (c << 1);
        g_tab[i] = (unsigned short)c;
    }
    int r[4]; __cpuid(r, 1); g_sse41 = (r[2] >> 19) & 1;
    if (crc_ok) g_crc_orig = (crc_fn)detour(base + crc, framed ? 5 : 6, (void*)crc_fast);
    if (floor_ok) g_floor_orig = (floor_fn)detour(base + floor_, 5, (void*)floor_fast);
    logf_("par: cell-hash CRC %s, CRT floor %s (SSE4.1 %s)", g_crc_orig ? "table-driven" : (crc_ok ? "detour failed" : "signature mismatch - original"),
          g_floor_orig ? "SSE4.1 fast path" : (floor_ok ? "detour failed" : "signature mismatch - original"), g_sse41 ? "yes" : "no: original floor");
}

void par_273_install(unsigned char* base)
{
    par_fluid_helpers_install(base, RVA_CRC, RVA_CRCBIT, R273(0x284745), R273(0x2847C5), RVA_FLOOR, RVA_CTRLFP, par_273_build() == PAR_273_57);
    par_273_nbr_install(base, g_ctl->dir);                               // SPH neighbour search on several threads (par_273_nbr.c)
    par_273_dyn_install(base, g_ctl->dir);                               // SPH density pass on several threads, same result (par_273_dyn.c)
    par_273_coll_install(base, g_ctl->dir);                              // skips collision tests that cannot reach (par_273_coll.c)
    half_install(base);                                                  // Mode 3: fluids every other frame at twice the timestep (off by default)
    { char p[MAX_PATH * 2]; wsprintfA(p, "%spar_nocryomode3.txt", g_ctl->dir);
      extern int par_273_nbr_mode3_ok(void);
      g_m3_ok = par_273_nbr_mode3_ok() && GetFileAttributesA(p) == INVALID_FILE_ATTRIBUTES;
      if (g_m3_ok) g_ctl->effects_status = 1;
      { char v[32] = ""; wsprintfA(p, "%spar_cryo3_step.txt", g_ctl->dir); HANDLE f = CreateFileA(p, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
        if (f != INVALID_HANDLE_VALUE) { DWORD got = 0; ReadFile(f, v, sizeof(v) - 1, &got, NULL); v[got] = 0; CloseHandle(f); } else GetEnvironmentVariableA("PXPAR_CRYO3_STEP", v, sizeof(v));
        if (v[0]) { double x = atof(v); if (x >= 0 && x <= 0.1) g_m3_step = (float)x; } }
      char e[16] = ""; wsprintfA(p, "%spar_enhanced.txt", g_ctl->dir);
      int start3 = GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES || (GetEnvironmentVariableA("PXPAR_CRYO_START_MODE", e, sizeof(e)) > 0 && !_stricmp(e, "enhanced"));
      if (g_m3_ok && start3 && g_ctl->enabled) { g_ctl->effects_mode = 1; logf_("par/273: starting in Mode 3 (par_enhanced.txt / PXPAR_CRYO_START_MODE=enhanced)"); }
      logf_("par/273: Mode 3 (UnhobbleX+) %s", g_m3_ok ? "offered" : GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES ? "withheld (par_nocryomode3.txt)" : "not available (the neighbour search is not hooked)"); }
    if (g_m3_ok) cryo_budget_install(base);
}
