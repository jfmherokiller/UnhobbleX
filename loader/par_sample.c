// par_sample.c - optional in-process sampling profiler (diagnostics only; nothing changes in the simulation).
//
// Switched on by PXPAR_SAMPLE=1 (or an empty par_sample.txt next to the loader). A helper thread wakes every ~1 ms, suspends each other thread of
// the process in turn, reads its EIP with GetThreadContext and resumes it. Samples are attributed to the module the EIP lies in; for PhysXCore.dll
// the exact RVA is counted as well, so hot functions can be found offline (map the RVAs to functions in a disassembler). Works under Wine/Proton,
// where an external profiler would need ptrace rights.
//
// Every PXPAR_SAMPLE_SECS seconds (default 10) the counts of that window are written to physx_sample.txt next to the loader and reset:
//   per thread: samples, share in the core / game / graphics / waiting (ntdll, win32u, kernelbase)
//   per module: samples (all threads)
//   PhysXCore.dll: the 400 hottest RVAs, with the thread they were seen on most
//   a second module (default PhysXLoader.dll; PXPAR_SAMPLE_MOD=<name.dll>, or the name on the first line of par_sample.txt): its 400 hottest RVAs
#include <windows.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void logf_(const char* fmt, ...);

#define MAX_MODS 512
#define MAX_THR  128
#define RVA_SLOTS 65536            // open addressing, power of two

typedef struct Mod { unsigned char *lo, *hi; char name[48]; unsigned n; } Mod;
typedef struct Thr { DWORD tid; HANDLE h; unsigned n, core, wait; unsigned per_mod[MAX_MODS]; } Thr;
typedef struct Rva { unsigned rva, n; } Rva;

static Mod g_mod[MAX_MODS]; static int g_nmod;
static Thr g_thr[MAX_THR]; static int g_nthr;
static Rva g_rva[RVA_SLOTS];
static unsigned char *g_core_lo, *g_core_hi, *g_self_lo, *g_self_hi;
static Rva g_srva[RVA_SLOTS];                 // the same for a second module: PXPAR_SAMPLE_MOD (default this loader)
static char g_mod2[48] = "PhysXLoader.dll";
static char g_out[MAX_PATH * 2];

static void refresh_modules(void)
{
    HMODULE m[MAX_MODS]; DWORD need = 0; MODULEINFO mi;
    if (!K32EnumProcessModules(GetCurrentProcess(), m, sizeof(m), &need)) return;
    int n = (int)(need / sizeof(HMODULE)); if (n > MAX_MODS) n = MAX_MODS;
    for (int i = 0; i < n; ++i) {
        if (!K32GetModuleInformation(GetCurrentProcess(), m[i], &mi, sizeof(mi))) continue;
        int j; for (j = 0; j < g_nmod; ++j) if (g_mod[j].lo == (unsigned char*)mi.lpBaseOfDll) break;
        if (j < g_nmod) continue;
        if (g_nmod >= MAX_MODS) break;
        Mod* d = &g_mod[g_nmod++]; char full[MAX_PATH];
        d->lo = (unsigned char*)mi.lpBaseOfDll; d->hi = d->lo + mi.SizeOfImage; d->n = 0;
        GetModuleFileNameA(m[i], full, MAX_PATH);
        const char* b = strrchr(full, '\\'); strncpy(d->name, b ? b + 1 : full, sizeof(d->name) - 1);
        if (!_stricmp(d->name, "PhysXCore.dll")) { g_core_lo = d->lo; g_core_hi = d->hi; }
        if (!_stricmp(d->name, g_mod2)) { g_self_lo = d->lo; g_self_hi = d->hi; }
    }
}

static int mod_of(unsigned char* p)
{
    for (int i = 0; i < g_nmod; ++i) if (p >= g_mod[i].lo && p < g_mod[i].hi) return i;
    return -1;
}

static int is_wait_mod(int m)
{
    if (m < 0) return 0;
    const char* n = g_mod[m].name;
    return !_stricmp(n, "ntdll.dll") || !_stricmp(n, "win32u.dll") || !_stricmp(n, "kernelbase.dll") || !_stricmp(n, "kernel32.dll");
}

static void refresh_threads(void)
{
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0); THREADENTRY32 te; te.dwSize = sizeof(te);
    if (s == INVALID_HANDLE_VALUE) return;
    DWORD pid = GetCurrentProcessId(), self = GetCurrentThreadId();
    static DWORD live[1024]; int nl = 0;
    if (Thread32First(s, &te)) do {
        if (te.th32OwnerProcessID == pid && te.th32ThreadID != self && nl < 1024) live[nl++] = te.th32ThreadID;
    } while (Thread32Next(s, &te));
    CloseHandle(s);
    int k = 0;                                                                   // drop threads that have exited (so new ones, e.g. worker pools, fit)
    for (int i = 0; i < g_nthr; ++i) {
        int on = 0; for (int j = 0; j < nl; ++j) if (live[j] == g_thr[i].tid) { on = 1; break; }
        if (on || g_thr[i].n) g_thr[k++] = g_thr[i]; else CloseHandle(g_thr[i].h);   // samples still to be reported: keep until the next dump
    }
    g_nthr = k;
    for (int j = 0; j < nl && g_nthr < MAX_THR; ++j) {
        int i; for (i = 0; i < g_nthr; ++i) if (g_thr[i].tid == live[j]) break;
        if (i < g_nthr) continue;
        HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, live[j]);
        if (!h) continue;
        memset(&g_thr[g_nthr], 0, sizeof(Thr)); g_thr[g_nthr].tid = live[j]; g_thr[g_nthr].h = h; ++g_nthr;
    }
}

static void count_rva_in(Rva* g_rva, unsigned rva)
{
    unsigned i = (rva * 2654435761u) & (RVA_SLOTS - 1);
    for (unsigned k = 0; k < RVA_SLOTS; ++k, i = (i + 1) & (RVA_SLOTS - 1)) {
        if (g_rva[i].n && g_rva[i].rva == rva) { ++g_rva[i].n; return; }
        if (!g_rva[i].n) { g_rva[i].rva = rva; g_rva[i].n = 1; return; }
    }
}

static void count_rva(unsigned rva) { count_rva_in(g_rva, rva); }
static int cmp_rva(const void* a, const void* b) { unsigned x = ((const Rva*)a)->n, y = ((const Rva*)b)->n; return x < y ? 1 : x > y ? -1 : 0; }

static void dump(double secs, unsigned rounds)
{
    FILE* f = fopen(g_out, "a"); if (!f) return;
    SYSTEMTIME st; GetLocalTime(&st);
    fprintf(f, "=== %02d:%02d:%02d window %.1f s, %u rounds (%.0f/s)\n", st.wHour, st.wMinute, st.wSecond, secs, rounds, rounds / secs);
    for (int t = 0; t < g_nthr; ++t) {
        Thr* T = &g_thr[t]; if (!T->n) continue;
        unsigned busy = T->n - T->wait; if (busy * 50 < rounds) continue;      // threads that ran < 2% of the window
        fprintf(f, "thread %5lu: %5.1f%% busy (%u of %u samples), core %5.1f%% of busy; top:", T->tid, 100.0 * busy / rounds, busy, T->n,
                busy ? 100.0 * T->core / busy : 0.0);
        for (int k = 0; k < 4; ++k) {                                            // its four busiest non-wait modules
            int best = -1; unsigned bn = 0;
            for (int m = 0; m < g_nmod; ++m) if (!is_wait_mod(m) && T->per_mod[m] > bn) { best = m; bn = T->per_mod[m]; }
            if (best < 0) break;
            fprintf(f, " %s %.1f%%", g_mod[best].name, 100.0 * bn / busy); T->per_mod[best] = 0;
        }
        fprintf(f, "\n");
    }
    unsigned tot = 0; static Rva top[RVA_SLOTS]; int n = 0;
    for (int i = 0; i < RVA_SLOTS; ++i) if (g_rva[i].n) { top[n++] = g_rva[i]; tot += g_rva[i].n; }
    qsort(top, n, sizeof(Rva), cmp_rva);
    fprintf(f, "PhysXCore.dll: %u samples, %d distinct RVAs; hottest:\n", tot, n);
    for (int i = 0; i < n && i < 400; ++i) fprintf(f, "  %08x %6u %5.2f%%\n", top[i].rva, top[i].n, 100.0 * top[i].n / (tot ? tot : 1));
    n = 0; tot = 0;
    for (int i = 0; i < RVA_SLOTS; ++i) if (g_srva[i].n) { top[n++] = g_srva[i]; tot += g_srva[i].n; }
    qsort(top, n, sizeof(Rva), cmp_rva);
    fprintf(f, "%s: %u samples, %d distinct RVAs; hottest:\n", g_mod2, tot, n);
    for (int i = 0; i < n && i < 400; ++i) fprintf(f, "  %08x %6u %5.2f%%\n", top[i].rva, top[i].n, 100.0 * top[i].n / (tot ? tot : 1));
    fclose(f);
    memset(g_rva, 0, sizeof(g_rva)); memset(g_srva, 0, sizeof(g_srva));
    for (int t = 0; t < g_nthr; ++t) { Thr* T = &g_thr[t]; T->n = T->core = T->wait = 0; memset(T->per_mod, 0, sizeof(T->per_mod)); }
}

static DWORD WINAPI sample_thread(LPVOID unused)
{
    char e[16]; DWORD secs = GetEnvironmentVariableA("PXPAR_SAMPLE_SECS", e, sizeof(e)) ? (DWORD)atoi(e) : 10; if (secs < 2) secs = 10;
    timeBeginPeriod(1);
    DWORD start = GetTickCount(), last_refresh = 0; unsigned rounds = 0;
    for (;;) {
        DWORD now = GetTickCount();
        if (now - last_refresh > 1000) { refresh_modules(); refresh_threads(); last_refresh = now; }
        for (int t = 0; t < g_nthr; ++t) {
            Thr* T = &g_thr[t]; CONTEXT c; c.ContextFlags = CONTEXT_CONTROL;
            if (SuspendThread(T->h) == (DWORD)-1) continue;
            BOOL ok = GetThreadContext(T->h, &c);
            ResumeThread(T->h);
            if (!ok) continue;
            unsigned char* ip = (unsigned char*)c.Eip; int m = mod_of(ip);
            ++T->n;
            if (is_wait_mod(m)) { ++T->wait; continue; }
            if (m >= 0) { ++T->per_mod[m]; ++g_mod[m].n; }
            if (ip >= g_core_lo && ip < g_core_hi) { ++T->core; count_rva((unsigned)(ip - g_core_lo)); }
            else if (ip >= g_self_lo && ip < g_self_hi) count_rva_in(g_srva, (unsigned)(ip - g_self_lo));
        }
        ++rounds;
        if (now - start >= secs * 1000) { dump((now - start) / 1000.0, rounds); start = now; rounds = 0; }
        Sleep(1);
    }
    return 0;
}

void par_sample_start(const char* dir)
{
    char e[8], p[MAX_PATH * 2]; snprintf(p, sizeof(p), "%spar_sample.txt", dir);
    int on = (GetEnvironmentVariableA("PXPAR_SAMPLE", e, sizeof(e)) && e[0] == '1') || GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES;
    if (!on) return;
    snprintf(g_out, sizeof(g_out), "%sphysx_sample.txt", dir);
    { char m[48]; if (GetEnvironmentVariableA("PXPAR_SAMPLE_MOD", m, sizeof m) && m[0]) strncpy(g_mod2, m, sizeof g_mod2 - 1);
      FILE* f = fopen(p, "r"); if (f) { if (fgets(m, sizeof m, f)) { char* e2 = m + strlen(m); while (e2 > m && (e2[-1] == '\n' || e2[-1] == '\r' || e2[-1] == ' ')) *--e2 = 0; if (m[0]) strncpy(g_mod2, m, sizeof g_mod2 - 1); } fclose(f); } }   // par_sample.txt may name it
    HANDLE h = CreateThread(NULL, 256 * 1024, sample_thread, NULL, 0, NULL);
    if (h) { SetThreadPriority(h, THREAD_PRIORITY_TIME_CRITICAL); CloseHandle(h); }
    logf_("par/sample: sampling profiler on -> %s (RVAs of PhysXCore.dll and %s)", g_out, g_mod2);
}
