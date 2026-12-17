// physx_loader.c - a minimal drop-in replacement for NVIDIA's PhysXLoader.dll (PhysX SDK 2.8.x), written for the
// Metro 2033 PhysX performance project.
//
// What it does, mirroring the behaviour of the original loader (version 2.8.4.10) for SDK versions < 2.8.4:
//   * NxCreatePhysicsSDK & co.: load PhysXCore.dll, call its NpCreatePhysicsSDK, remember the SDK pointer
//   * NxGetCookingLib: load PhysXCooking.dll, call its NxGetCookingInterface
//   * NxGet{Physics,Foundation}SDK / Allocator / UtilLib, NxReleasePhysicsSDK: thin wrappers around the core's Np* exports
// Where the core comes from:
//   1. a PhysXCore.dll / PhysXCooking.dll next to this DLL (our own / patched build), else
//   2. the installed runtime, exactly as NVIDIA's loader finds it: HKLM (32-bit view)
//      "Software\NVIDIA Corporation\PhysX\Runtimes" or "Software\Ageia Technologies" -> value "PhysXCore Path",
//      then "\v<major>.<minor>.<bugfix>\PhysXCore.dll".
// No signature check is performed; this loader loads whatever core it is pointed at.
// Diagnostics: physx_loader.log next to this DLL (calls, results, and a vectored exception logger).
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include "par_ctl.h"

// ------------------------------------------------------------------------------------------------ logging
static char g_dir[MAX_PATH];
static CRITICAL_SECTION g_cs;
static HANDLE g_log = INVALID_HANDLE_VALUE;

void logf_(const char* fmt, ...)
{
    char buf[1024]; DWORD n, w;
    if (g_log == INVALID_HANDLE_VALUE) return;
    EnterCriticalSection(&g_cs);
    SYSTEMTIME st; GetLocalTime(&st);
    n = (DWORD)sprintf(buf, "%02d:%02d:%02d.%03d [t%lu] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, GetCurrentThreadId());
    va_list ap; va_start(ap, fmt);
    int r = _vsnprintf(buf + n, sizeof(buf) - n - 2, fmt, ap);
    va_end(ap);
    n += (r < 0) ? (DWORD)(sizeof(buf) - n - 2) : (DWORD)r;   // too long: keep the part that fits
    buf[n++] = '\n';
    WriteFile(g_log, buf, n, &w, NULL);       // no FlushFileBuffers: the OS cache survives a crash, and a flush can stall the (physics) thread for tens of ms
    LeaveCriticalSection(&g_cs);
}

static const char* modname(void* addr, char* out, size_t cap, unsigned* off)
{
    HMODULE m = NULL; out[0] = 0; *off = 0;
    if (addr && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)addr, &m) && m) {
        char full[MAX_PATH]; GetModuleFileNameA(m, full, MAX_PATH);
        const char* b = strrchr(full, '\\'); strncpy(out, b ? b + 1 : full, cap - 1); out[cap - 1] = 0;
        *off = (unsigned)((char*)addr - (char*)m);
    }
    return out;
}

static volatile LONG g_exc_count = 0;
static LONG CALLBACK veh(PEXCEPTION_POINTERS ep)
{
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code == 0xE06D7363 || code == 0x40010006 || code == 0x4001000A || code == 0x406D1388 || code == 0x80000003 || code == 0x80000004 || code == 0x40010005)
        return EXCEPTION_CONTINUE_SEARCH;
    if (InterlockedIncrement(&g_exc_count) > 40) return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT* c = ep->ContextRecord; char mn[128]; unsigned off;
    modname((void*)c->Eip, mn, sizeof(mn), &off);
    logf_("EXCEPTION code=%08lx addr=%p in %s+0x%x (info %p %p)", code, ep->ExceptionRecord->ExceptionAddress, mn, off,
          (void*)(ep->ExceptionRecord->NumberParameters > 0 ? ep->ExceptionRecord->ExceptionInformation[0] : 0),
          (void*)(ep->ExceptionRecord->NumberParameters > 1 ? ep->ExceptionRecord->ExceptionInformation[1] : 0));
    logf_("  eax=%08lx ebx=%08lx ecx=%08lx edx=%08lx esi=%08lx edi=%08lx ebp=%08lx esp=%08lx", c->Eax, c->Ebx, c->Ecx, c->Edx, c->Esi, c->Edi, c->Ebp, c->Esp);
    DWORD* sp = (DWORD*)c->Esp; int shown = 0;
    for (int i = 0; i < 256 && shown < 14 && !IsBadReadPtr(sp + i, 4); ++i) {
        modname((void*)sp[i], mn, sizeof(mn), &off);
        if (mn[0] && (strstr(mn, "PhysX") || strstr(mn, "metro2033"))) { logf_("  stack+%03x: %08lx %s+0x%x", i * 4, sp[i], mn, off); ++shown; }
    }
    // Wild jump diagnostics (an access violation whose EIP lies in no module): list every stack dword that is a plausible return address
    // (the bytes before it encode a call) with module+offset, back to the stack base, so the real call chain is visible even when the frame
    // that jumped was FPO or the return address it used was corrupted.  PXPAR_CRASHDUMP=1 also writes one full-memory minidump to
    // <game>\unhobblex_wild_jump.dmp.
    char eipmod[128]; unsigned eipoff; modname((void*)c->Eip, eipmod, sizeof(eipmod), &eipoff);   // (mn was reused by the stack loop above)
    if (code == 0xC0000005 && !eipmod[0]) {
        static LONG wild = 0;
        if (InterlockedIncrement(&wild) == 1) {
            NT_TIB* tib = (NT_TIB*)NtCurrentTeb(); DWORD* top = (DWORD*)tib->StackBase; int n = 0;
            for (DWORD* p = (DWORD*)c->Esp - 16; p < top && n < 80; ++p) {
                if (IsBadReadPtr(p, 4)) continue;
                unsigned char* v = (unsigned char*)*p; char m2[128]; unsigned o2;
                if (!modname(v, m2, sizeof(m2), &o2)[0] || IsBadReadPtr(v - 7, 7)) continue;
                int call = v[-5] == 0xE8 || (v[-2] == 0xFF && (v[-1] & 0xF8) == 0xD0) || (v[-3] == 0xFF && (v[-2] & 0xF8) == 0x50) ||
                           (v[-6] == 0xFF && (v[-5] == 0x15 || (v[-5] & 0xF8) == 0x90)) || (v[-2] == 0xFF && (v[-1] & 0xF8) == 0x10) ||
                           (v[-7] == 0xFF && v[-6] == 0x94) || (v[-4] == 0xFF && v[-3] == 0x54);
                if (call) { logf_("  wild: esp%+05d: %08lx %s+0x%x", (int)((char*)p - (char*)c->Esp), *p, m2, o2); ++n; }
            }
            char e2[8];
            if (GetEnvironmentVariableA("PXPAR_CRASHDUMP", e2, sizeof(e2)) && e2[0] == '1') {
                typedef BOOL (WINAPI *dump_fn)(HANDLE, DWORD, HANDLE, int, void*, void*, void*);
                HMODULE dh = LoadLibraryA("dbghelp.dll"); dump_fn dump = dh ? (dump_fn)GetProcAddress(dh, "MiniDumpWriteDump") : NULL;
                char path[MAX_PATH * 2]; snprintf(path, sizeof(path), "%sunhobblex_wild_jump.dmp", g_dir);
                HANDLE f = dump ? CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL) : INVALID_HANDLE_VALUE;
                if (f != INVALID_HANDLE_VALUE) {
                    struct { DWORD tid; PEXCEPTION_POINTERS ep; BOOL client; } info = { GetCurrentThreadId(), ep, FALSE };
                    BOOL ok = dump(GetCurrentProcess(), GetCurrentProcessId(), f, 0x2 /* full memory */, &info, NULL, NULL);
                    CloseHandle(f); logf_("  wild: memory dump %s %s", path, ok ? "written" : "FAILED");
                }
            }
        }
    }
    // Own-fluid preview diagnostics: an access violation in BL2's packet sync (0x847510..0x847746) writes one memory dump with the
    // game's heap to %TEMP%\unhobblex_bl2_packet_sync.dmp (large: about the game's memory use), for offline analysis with cdb.
    {
        static LONG dumped = 0; char e[8];
        if (code == 0xC0000005 && GetEnvironmentVariableA("PXPAR_BL2_OWNFLUID", e, sizeof(e)) && e[0] == '1') {
            char eip_mod[128]; unsigned eip_off; modname((void*)c->Eip, eip_mod, sizeof(eip_mod), &eip_off);
            // Also the core fluid's step end (PhysXCore.dll 0x1629c0..0x162d70: id map rebuild), as unhobblex_bl2_fluid_step.dmp.
            const int sync = !_stricmp(eip_mod, "Borderlands2.exe") && eip_off >= 0x847510 && eip_off < 0x847746;
            const int step = !_stricmp(eip_mod, "PhysXCore.dll") && eip_off >= 0x1629c0 && eip_off < 0x162d70;
            if ((sync || step) && !InterlockedExchange(&dumped, 1)) {
                typedef BOOL (WINAPI *dump_fn)(HANDLE, DWORD, HANDLE, int, void*, void*, void*);
                HMODULE dh = LoadLibraryA("dbghelp.dll"); dump_fn dump = dh ? (dump_fn)GetProcAddress(dh, "MiniDumpWriteDump") : NULL;
                char path[MAX_PATH]; DWORD n = GetTempPathA(MAX_PATH, path);
                if (dump && n && n < MAX_PATH - 40) {
                    strcat(path, sync ? "unhobblex_bl2_packet_sync.dmp" : "unhobblex_bl2_fluid_step.dmp");
                    HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
                    if (f != INVALID_HANDLE_VALUE) {
                        struct { DWORD tid; PEXCEPTION_POINTERS ep; BOOL client; } info = { GetCurrentThreadId(), ep, FALSE };
                        BOOL ok = dump(GetCurrentProcess(), GetCurrentProcessId(), f, 0x2 | 0x1 | 0x200 /* data segs, handles, private r/w */, &info, NULL, NULL);
                        CloseHandle(f); logf_("  %s fault: memory dump %s %s", sync ? "packet sync" : "fluid step", path, ok ? "written" : "FAILED");
                    }
                }
            }
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

// ------------------------------------------------------------------------------------------------ module location
static HMODULE g_core, g_cooking;
static void *g_sdk, *g_util;

static int read_runtime_path(const char* key, char* out, DWORD cap)
{
    HKEY k; DWORD type = 0, sz = cap; int ok = 0;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, key, 0, KEY_READ | KEY_WOW64_32KEY, &k) != ERROR_SUCCESS) return 0;
    if (RegQueryValueExA(k, "PhysXCore Path", NULL, &type, (BYTE*)out, &sz) == ERROR_SUCCESS && type == REG_SZ) ok = 1;
    RegCloseKey(k);
    return ok;
}

// The 2.7.3-2.8.3 runtime cores import their CUDA DLLs from PhysX\Common, which the PhysX installer puts on the system PATH. A game started before
// that install (same logon) still has the old PATH, so the core fails with error 126 - also under NVIDIA's own loader. Retry once with <base>\..\Common
// at the front of this process's PATH, then put PATH back exactly as it was.
static HMODULE load_with_common(const char* base, const char* path)
{
    char common[MAX_PATH * 2];
    size_t n = strlen(base);
    while (n && (base[n - 1] == '\\' || base[n - 1] == '/')) --n;
    snprintf(common, sizeof(common), "%.*s\\..\\Common", (int)n, base);
    char full[MAX_PATH * 2];
    if (!GetFullPathNameA(common, sizeof(full), full, NULL) || GetFileAttributesA(full) == INVALID_FILE_ATTRIBUTES) return NULL;
    DWORD len = GetEnvironmentVariableA("PATH", NULL, 0);    // includes the terminator; 0 = no PATH at all
    char* old = (char*)malloc(len + 1);
    char* add = (char*)malloc(strlen(full) + len + 2);
    if (!old || !add) { free(old); free(add); return NULL; }
    old[0] = 0;
    if (len) GetEnvironmentVariableA("PATH", old, len);
    sprintf(add, len ? "%s;%s" : "%s", full, old);
    SetEnvironmentVariableA("PATH", add);
    HMODULE m = LoadLibraryA(path);
    DWORD err = GetLastError();
    SetEnvironmentVariableA("PATH", len ? old : NULL);
    logf_("load %s (runtime, with %s) -> %p (err %lu)", path, full, (void*)m, err);
    free(old); free(add);
    return m;
}

// Load <name> from beside this DLL, else from the pinned runtime, else from the installed runtime's \v<maj>.<min>.<fix>\ directory.
// `local` = the file name to look for beside this DLL (NULL: installed runtime only).
// The pinned runtime is UnhobbleX_PhysX\v<maj>.<min>.<fix>\ next to this DLL: the panel unpacks it from the PhysX installer that came with the game,
// so the game gets the core its developers shipped whatever PhysX System Software is installed. That folder also holds the core's cudart DLL,
// found through LOAD_WITH_ALTERED_SEARCH_PATH.
static unsigned processor_request(void);
static int runtime_first(void);
static HMODULE load_updated_core(unsigned ver);
static HMODULE load_runtime(const char* name, unsigned ver, int quiet)
{
    char path[MAX_PATH * 2];
    static const char* keys[] = { "Software\\NVIDIA Corporation\\PhysX\\Runtimes", "Software\\Ageia Technologies" };
    for (int i = 0; i < 2; ++i) {
        char base[MAX_PATH] = { 0 };
        if (!read_runtime_path(keys[i], base, sizeof(base))) continue;
        snprintf(path, sizeof(path), "%s\\v%u.%u.%u\\%s", base, ver >> 24, (ver >> 16) & 0xff, (ver >> 8) & 0xff, name);
        if (quiet && GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) continue;
        HMODULE m = LoadLibraryA(path);
        DWORD err = GetLastError();
        logf_("load %s (runtime) -> %p (err %lu)", path, (void*)m, err);
        if (m) return m;
        if (err == ERROR_MOD_NOT_FOUND) m = load_with_common(base, path);
        if (m) return m;
    }
    return NULL;
}
static HMODULE load_module_as(const char* local, const char* name, unsigned ver)
{
    char path[MAX_PATH * 2];
    if (runtime_first()) {                       // GPU PhysX: NVIDIA's current runtime build (see runtime_first), else the usual order below
        HMODULE m = load_runtime(name, ver, 1);
        if (m) return m;
        if (!_stricmp(name, "PhysXCore.dll")) { m = load_updated_core(ver); if (m) return m; }   // 2.8.4: no \v folder, the core NVIDIA's own loaders find (below)
    }
    snprintf(path, sizeof(path), "%s%s", g_dir, local ? local : "");
    if (local && GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) {
        HMODULE m = LoadLibraryA(path);
        logf_("load %s (local) -> %p (err %lu)", path, (void*)m, GetLastError());
        if (m) return m;
    }
    snprintf(path, sizeof(path), "%sUnhobbleX_PhysX\\v%u.%u.%u\\%s", g_dir, ver >> 24, (ver >> 16) & 0xff, (ver >> 8) & 0xff, name);
    if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) {
        HMODULE m = LoadLibraryExA(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
        logf_("load %s (pinned) -> %p (err %lu)", path, (void*)m, GetLastError());
        if (m) return m;
    }
    { HMODULE m = load_runtime(name, ver, 0); if (m) return m; }
    logf_("could not load %s for version 0x%08x", name, ver);
    return NULL;
}

static HMODULE load_module(const char* name, unsigned ver) { return load_module_as(name, name, ver); }

// SDK 2.8.0 and older called the cooking library NxCooking.dll: their loader (checked in Mirror's Edge's 2.8.0.7 one) takes the game's own NxCooking.dll,
// else the runtime's PhysXCooking.dll - and never a PhysXCooking.dll that happens to lie in the game folder.
static HMODULE load_cooking(unsigned ver)
{
    if (ver >= 0x02080100) return load_module("PhysXCooking.dll", ver);
    return load_module_as("NxCooking.dll", "PhysXCooking.dll", ver);
}

void* par_sdk(void) { return g_sdk; }                      // for the optional profiler logging (par_prof.c)
void par_install(HMODULE core, const char* dir);
void par_report(void);
void par_bg_start(const char* dir);
void par_bl2_ue3_start(const char* dir);
void par_metro_take_start(const char* dir);
void par_sample_start(const char* dir);

static HMODULE get_core(unsigned ver)
{
    static HMODULE hooked;                            // NxReleasePhysicsSDK forgets g_core but the (patched) core stays loaded
    if (!g_core) {
        g_core = load_module("PhysXCore.dll", ver);
        if (g_core && g_core != hooked) {
            // the core's patched code, the Present hook and our threads point into this DLL: it must never be unloaded
            HMODULE self; GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, (LPCSTR)&get_core, &self);
            hooked = g_core;
            par_install(g_core, g_dir);               // optional multi-threaded fluid collision (see par.c)
        }
    }
    return g_core;
}

static void* core_fn(const char* name) { return g_core ? (void*)GetProcAddress(g_core, name) : NULL; }

// ------------------------------------------------------------------------------------------------ CPU or GPU PhysX
// The core picks the processor once, when the game creates the SDK, from the NVIDIA Control Panel setting (PhysX processor: the driver keeps it as nvlddmkm\Parameters\NVAPI
// physxGpuId, all zero for CPU) and the descriptor's NX_SDKF_NO_HARDWARE flag (bit 0 of NxPhysicsSDKDesc.flags, 2.7.3 .. 2.8.4).  The NVIDIA setting decides: the games
// ask the driver themselves whether GPU PhysX is there and pick GPU-only effects from that, so keeping one on the CPU behind the setting's back lost those effects (Arkham
// Asylum with the setting on GPU ran without PhysX effects).  physx_processor.txt is no longer read; PXPAR_PHYSX_PROCESSOR=cpu remains for developer tests only and sets
// the flag in a copy of the descriptor.  Afterwards NxPhysicsSDK::getHWVersion (vtable slot 31 in every core the games use, 2.7.3 to BL2's 2.8.4; checked against
// getInternalVersion at slot 29) says what the core chose, and ParCtl.physx_processor publishes it.
#define SDKF_NO_HARDWARE 1u
static unsigned processor_request(void)
{
    char v[16] = { 0 };
    if (!GetEnvironmentVariableA("PXPAR_PHYSX_PROCESSOR", v, sizeof(v))) v[0] = 0;
    if (!_strnicmp(v, "cpu", 3)) return PC_PROC_REQ_CPU;
    if (!_strnicmp(v, "gpu", 3)) return PC_PROC_REQ_GPU;
    return PC_PROC_REQ_AUTO;
}

// The NVIDIA Control Panel's PhysX processor names a graphics card (physxGpuId not all zero), or is on Auto-select (NVTweak\NvCplPhysxAuto = 1).
static int nvidia_gpu_selected(void)
{
    HKEY k; int gpu = 0;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SYSTEM\\CurrentControlSet\\Services\\nvlddmkm\\Parameters\\NVAPI", 0, KEY_READ | KEY_WOW64_64KEY, &k) == ERROR_SUCCESS) {
        unsigned char id[16]; DWORD n = sizeof(id), type = 0;
        if (RegQueryValueExA(k, "physxGpuId", NULL, &type, id, &n) == ERROR_SUCCESS) for (DWORD i = 0; i < n; ++i) if (id[i]) gpu = 1;
        RegCloseKey(k);
    }
    if (!gpu && RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SYSTEM\\CurrentControlSet\\Services\\nvlddmkm\\Parameters\\Global\\NVTweak", 0, KEY_READ | KEY_WOW64_64KEY, &k) == ERROR_SUCCESS) {
        DWORD v = 0, n = sizeof(v), type = 0;
        if (RegQueryValueExA(k, "NvCplPhysxAuto", NULL, &type, (LPBYTE)&v, &n) == ERROR_SUCCESS && type == REG_DWORD && v == 1) gpu = 1;
        RegCloseKey(k);
    }
    return gpu;
}

// A run that can end up on the GPU takes NVIDIA's installed runtime build of the core first, before the game's own copy or the one pinned from the game's PhysX installer.
// Those 2009/2010 builds report GPU PhysX and accept hardware fluids, but simulate nothing on current graphics cards: checked on an RTX 3090 with Mafia II's 2.8.3.37 and
// Arkham's 2.8.1.33 (a hardware SPH fluid wrote 0 particles in 60 steps), while NVIDIA's 2017 builds of the same versions ran it.  The CPU hooks need the shipped builds,
// but on the GPU they are off anyway.  "cpu" keeps the usual order; "auto" follows the NVIDIA setting.
// Developer test: physx_core.txt next to this DLL saying "runtime" takes NVIDIA's runtime build on the CPU too (the CPU hooks do not know it, so they stay out), to tell a
// fault of the game's own build from one of the loader's set-up (Arkham's papers frozen in the air on CPU PhysX, fine on the GPU).
static int runtime_core_requested(void)
{
    char p[MAX_PATH * 2], v[16] = { 0 }; snprintf(p, sizeof(p), "%sphysx_core.txt", g_dir);
    FILE* f = fopen(p, "r"); if (!f) return 0;
    if (!fgets(v, sizeof(v), f)) v[0] = 0; fclose(f);
    return !_strnicmp(v, "runtime", 7);
}
static int runtime_first(void)
{
    static int v = -1;
    if (v < 0 && runtime_core_requested()) { v = 1; logf_("PhysX core: physx_core.txt asks for NVIDIA's installed runtime build (developer test)"); }
    if (v < 0) {
        unsigned r = processor_request();
        v = r == PC_PROC_REQ_GPU || (r == PC_PROC_REQ_AUTO && nvidia_gpu_selected());
        if (v) logf_("PhysX processor: GPU %s - NVIDIA's installed runtime core is used when it has this version", r == PC_PROC_REQ_GPU ? "requested" : "selected in the NVIDIA settings");
    }
    return v;
}

static int sdk_hw_version(void* sdk)
{
    int hw = -1;
    __try { hw = ((int (__fastcall*)(void*, void*))(*(void***)sdk)[31])(sdk, NULL); }
    __except (EXCEPTION_EXECUTE_HANDLER) { hw = -1; }
    return hw;
}

// What the SDK the game just got runs on: ParCtl.physx_processor for the panel, and the CPU hooks off on the GPU (GPU PhysX is the reference: NVIDIA's path, nothing of ours).
static void publish_processor(void* sdk, unsigned request)
{
    int hw = sdk_hw_version(sdk);
    logf_("  PhysX processor: %s (getHWVersion %d)", hw > 0 ? "GPU" : hw == 0 ? "CPU" : "unknown", hw);
    if (hw >= 0) g_ctl->physx_processor = PC_PROC_KNOWN | request << 4 | (hw > 0 ? PC_PROC_GPU : PC_PROC_CPU);
    if (hw > 0 && g_ctl->enabled) { g_ctl->enabled = 0; logf_("  GPU PhysX: the CPU hooks start off"); }
}

// ------------------------------------------------------------------------------------------------ GPU PhysX: the core NVIDIA's own loaders find
// NVIDIA's installed runtime keeps the 2.8.4 cores (Arkham City, Borderlands 2) in Engine\<id>\PhysXCore.dll, not in a \v2.8.4\ folder.  The loaders the games shipped reach them through
// PhysXUpdateLoader's table (HKLM Software\NVIDIA Corporation\PhysXUpdateLoader\DllTable\<GUID>\dll_path) by a GUID the game carries: Arkham City's original loader holds its GUID,
// Borderlands 2's executable holds its own (the two stock builds then run NVIDIA's 2.8.4.11 and 2.8.4.9 cores).  Without that this loader falls back to the 2012-14 core in the game
// folder, and with the hardware fluids these games ask for on a current card it crashes (Arkham City) or stalls (Borderlands 2), which the stock loaders do not.  So on GPU, when the runtime
// has no \v<version>\ folder, the GUIDs in the game's executable, then in the original loader kept beside this DLL (PhysXLoader.dll.orig*: NVIDIA's, never our own build), are looked up in
// that table, and the first that names an installed PhysXCore.dll is loaded.  The CPU hooks do not know such a core and stay out, as for every GPU core.

static int guid_at(const unsigned char* p)                // an 8-4-4-4-12 GUID written as text
{
    for (int i = 0; i < 36; ++i) {
        unsigned char c = p[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) { if (c != '-') return 0; }
        else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return 0;
    }
    return 1;
}

static int updated_core_path(const unsigned char* guid, char* out, DWORD cap)     // the table's dll_path for a GUID (32-bit registry view, as the loaders read it)
{
    char key[160]; HKEY k; DWORD type = 0, sz = cap; int ok = 0;
    snprintf(key, sizeof(key), "SOFTWARE\\NVIDIA Corporation\\PhysXUpdateLoader\\DllTable\\%.36s", (const char*)guid);
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, key, 0, KEY_READ | KEY_WOW64_32KEY, &k) != ERROR_SUCCESS) return 0;
    if (RegQueryValueExA(k, "dll_path", NULL, &type, (BYTE*)out, &sz) == ERROR_SUCCESS && type == REG_SZ && sz > 1 && sz < cap) ok = 1;
    RegCloseKey(k);
    return ok;
}

static HMODULE load_core_of_guid(const unsigned char* guid, const char* source)
{
    char path[MAX_PATH * 2];
    if (!updated_core_path(guid, path, sizeof(path))) return NULL;
    const char* name = strrchr(path, '\\');
    if (!name || _stricmp(name + 1, "PhysXCore.dll") || GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) return NULL;
    HMODULE m = LoadLibraryA(path);
    DWORD err = GetLastError();
    if (!m && err == ERROR_MOD_NOT_FOUND) {                   // its cudart DLL lives in PhysX\Common (as load_with_common): two folders up from the core is the runtime's base
        char base[MAX_PATH * 2]; snprintf(base, sizeof(base), "%s", path);
        for (int up = 0; up < 2; ++up) { char* cut = strrchr(base, '\\'); if (cut) *cut = 0; }
        m = load_with_common(base, path);
    }
    logf_("load %s (NVIDIA's core for the GUID %.36s in %s) -> %p (err %lu)", path, (const char*)guid, source, (void*)m, err);
    return m;
}

// Every GUID in a file (read in pieces: the executables are tens of MB, and a 32-bit game's address space is not to be spent on a copy); the first that loads a core wins.
static HMODULE load_core_by_guids_in(const char* file, const char* source, unsigned long long max_size, int* is_ours)
{
    FILE* f = fopen(file, "rb"); if (!f) return NULL;
    _fseeki64(f, 0, SEEK_END); long long size = _ftelli64(f); _fseeki64(f, 0, SEEK_SET);
    if (size <= 0 || (max_size && (unsigned long long)size > max_size)) { fclose(f); return NULL; }
    enum { CHUNK = 1 << 20, OVERLAP = 36 };
    unsigned char* buf = (unsigned char*)malloc(CHUNK + OVERLAP);
    if (!buf) { fclose(f); return NULL; }
    HMODULE found = NULL; size_t keep = 0;
    for (;;) {
        size_t got = fread(buf + keep, 1, CHUNK, f), n = keep + got;
        if (is_ours) for (size_t i = 0; i + 19 <= n; ++i) if (buf[i] == 'p' && !memcmp(buf + i, "physx_loader attach", 19)) { *is_ours = 1; break; }
        if (is_ours && *is_ours) break;
        for (size_t i = 0; i + 36 <= n && !found; ++i) if (buf[i + 8] == '-' && guid_at(buf + i)) found = load_core_of_guid(buf + i, source);
        if (found || got < CHUNK) break;
        keep = n >= OVERLAP ? OVERLAP : n; memmove(buf, buf + n - keep, keep);
    }
    free(buf); fclose(f);
    return found;
}

static HMODULE load_updated_core(unsigned ver)
{
    if (ver < 0x02080400) return NULL;                        // older SDKs have their \v<version>\ folders: the paths already verified
    char path[MAX_PATH * 2];
    if (GetModuleFileNameA(NULL, path, sizeof(path))) { HMODULE m = load_core_by_guids_in(path, "the game's executable", 0, NULL); if (m) return m; }
    char pattern[MAX_PATH * 2]; WIN32_FIND_DATAA fd;
    snprintf(pattern, sizeof(pattern), "%sPhysXLoader.dll.orig*", g_dir);
    HMODULE found = NULL;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.nFileSizeHigh) continue;
            snprintf(path, sizeof(path), "%s%s", g_dir, fd.cFileName);
            int ours = 0;                                     // NVIDIA's own loader only: small, and without this loader's marker text
            found = load_core_by_guids_in(path, "the game's original loader", 262144, &ours);
        } while (!found && FindNextFileA(h, &fd));
        FindClose(h);
    }
    if (!found) logf_("GPU PhysX: SDK 0x%08x has no runtime folder and no GUID of an installed core was found - the game's own core is used", ver);
    return found;
}

// ------------------------------------------------------------------------------------------------ exports
typedef void* (__cdecl *CreateFn)(unsigned, void*, void*, const void*, unsigned*);
typedef int   (__cdecl *ReleaseFn)(void*);
typedef void* (__cdecl *NoArgFn)(void);
typedef void* (__cdecl *OneArgFn)(unsigned);

static void dump_desc(const void* desc)
{
    if (!desc || IsBadReadPtr(desc, 48)) { logf_("  desc=%p (unreadable)", desc); return; }
    const unsigned* d = (const unsigned*)desc;
    logf_("  desc=%p: %08x %08x %08x %08x %08x %08x %08x %08x", desc, d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
}

__declspec(dllexport) void* __cdecl NxCreatePhysicsSDK(unsigned ver, void* alloc, void* stream, const void* desc, unsigned* err)
{
    logf_("NxCreatePhysicsSDK ver=0x%08x alloc=%p stream=%p err=%p", ver, alloc, stream, err);
    dump_desc(desc);
    if (ver <= 0x02060100) err = NULL;      // older SDKs have no error out-parameter
    else if (err) *err = 1;                 // NXCE_PHYSX_NOT_FOUND until proven otherwise
    if (!get_core(ver)) return NULL;
    CreateFn f = (CreateFn)core_fn("NpCreatePhysicsSDK");
    if (!f) { logf_("  core has no NpCreatePhysicsSDK"); return NULL; }
    unsigned request = processor_request();
    unsigned copy[16];                                    // larger than any NxPhysicsSDKDesc (7 dwords in 2.8.4); the core reads only its own size
    if (request == PC_PROC_REQ_CPU) {
        static const unsigned defaults[16] = { 0x10000, 256, 2048, 0, SDKF_NO_HARDWARE, 32, 0xffffffffu };
        memcpy(copy, defaults, sizeof(copy));
        if (desc && !IsBadReadPtr(desc, 7 * sizeof(unsigned))) memcpy(copy, desc, 7 * sizeof(unsigned));
        copy[4] |= SDKF_NO_HARDWARE;
        logf_("  PhysX processor request: cpu (descriptor flags 0x%08x -> 0x%08x)", desc ? ((const unsigned*)desc)[4] : 0u, copy[4]);
        desc = copy;
    } else logf_("  PhysX processor request: %s (the NVIDIA setting decides)", request == PC_PROC_REQ_GPU ? "gpu" : "auto");
    unsigned e = 0;
    void* sdk = f(ver, alloc, stream, desc, &e);
    g_sdk = sdk;
    if (err) *err = e;
    logf_("  -> sdk=%p errorCode=%u", sdk, e);
    if (sdk) publish_processor(sdk, request);
    return sdk;
}

__declspec(dllexport) void* __cdecl NxCreatePhysicsSDKWithID(unsigned ver, const char* company, const char* app, const char* appver,
                                                             const char* appuser, void* alloc, void* stream, const void* desc, unsigned* err)
{
    return NxCreatePhysicsSDK(ver, alloc, stream, desc, err);
}

__declspec(dllexport) void* __cdecl NxGetCookingLib(unsigned ver)
{
    logf_("NxGetCookingLib ver=0x%08x", ver);
    if (!g_cooking) g_cooking = load_cooking(ver);
    if (!g_cooking) return NULL;
    OneArgFn f = (OneArgFn)GetProcAddress(g_cooking, "NxGetCookingInterface");
    void* r = f ? f(ver) : NULL;
    logf_("  -> cooking interface %p", r);
    return r;
}

__declspec(dllexport) void* __cdecl NxGetCookingLibWithID(unsigned ver) { return NxGetCookingLib(ver); }

__declspec(dllexport) void* __cdecl NxCreateModule(const char* name, const char* guid, unsigned ver)
{
    logf_("NxCreateModule %s ver=0x%08x", name ? name : "(null)", ver);
    if (name && !_stricmp(name, "PhysXCore")) return get_core(ver);
    if (name && !_stricmp(name, "PhysXCooking")) { if (!g_cooking) g_cooking = load_cooking(ver); return g_cooking; }
    return NULL;
}

// The following simply forward to the core's matching Np* export (argument-less in practice).
__declspec(dllexport) void* __cdecl NxGetPhysicsSDK(void)          { NoArgFn f = (NoArgFn)core_fn("NpGetPhysicsSDK");          return f ? f() : NULL; }
__declspec(dllexport) void* __cdecl NxGetFoundationSDK(void)       { NoArgFn f = (NoArgFn)core_fn("NpGetFoundationSDK");       return f ? f() : NULL; }
__declspec(dllexport) void* __cdecl NxGetPhysicsSDKAllocator(void) { NoArgFn f = (NoArgFn)core_fn("NpGetPhysicsSDKAllocator"); return f ? f() : NULL; }

__declspec(dllexport) void* __cdecl NxGetUtilLib(void)
{
    if (!g_util && g_core) {
        NoArgFn f = (NoArgFn)core_fn("NpGetUtilLib");
        if (f) g_util = f();
    }
    return g_util;
}

__declspec(dllexport) void __cdecl NxReleasePhysicsSDK(void* sdk)
{
    logf_("NxReleasePhysicsSDK %p", sdk);
    if (!sdk) return;
    if (g_sdk) {
        if (g_core) {
            ReleaseFn f = (ReleaseFn)core_fn("NpReleasePhysicsSDK");
            if (f) { if (f(sdk)) return; }                       // non-zero: SDK still referenced, keep state
            else ((void(__fastcall*)(void*, void*))(*(void***)g_sdk)[1])(g_sdk, NULL);
        } else
            ((void(__fastcall*)(void*, void*))(*(void***)g_sdk)[1])(g_sdk, NULL);
    }
    g_sdk = NULL; g_util = NULL;
    if (g_core) g_core = NULL;                                    // like the original: forget, don't unload
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID res)
{
    if (reason == DLL_PROCESS_ATTACH) {
        InitializeCriticalSection(&g_cs);
        GetModuleFileNameA(h, g_dir, MAX_PATH);
        char* s = strrchr(g_dir, '\\'); if (s) s[1] = 0;
        char p[MAX_PATH]; snprintf(p, sizeof(p), "%sphysx_loader.log", g_dir);
        g_log = CreateFileA(p, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        logf_("physx_loader attach, pid %lu, dir %s (reports work in unhobblex_working.txt)", GetCurrentProcessId(), g_dir);
        AddVectoredExceptionHandler(1, veh);
        par_bg_start(g_dir);        // optional background mode (par_bgactive.txt): before the game can create and show its window
        par_bl2_ue3_start(g_dir);   // BL2 only, PXPAR_BL2_UE3=1: native engine access and hooks, with a self-test (par_bl2_ue3.c)
        par_metro_take_start(g_dir); // Last Light only, par_metro_take.txt: scripted firing for a benchmark take (par_metro_take.c)
        par_sample_start(g_dir);     // optional sampling profiler (PXPAR_SAMPLE=1 / par_sample.txt): physx_sample.txt (par_sample.c)
    } else if (reason == DLL_PROCESS_DETACH) {
        par_report();
        logf_("physx_loader detach (process ending)");
    }
    return TRUE;
}
