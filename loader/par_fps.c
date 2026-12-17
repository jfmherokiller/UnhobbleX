// par_fps.c - frame timing for the control panel: counts the game's Present() calls (Direct3D 9, and DXGI = Direct3D 10/11/12).
//
// Read-only, nothing is drawn.  A background thread waits until the game has loaded d3d9.dll (or dxgi.dll + d3d10/11) and has had a few seconds to create
// its own device.  It then creates a throw-away device / swap chain on a hidden window ONLY to learn the address of the Present *function* (on current
// Windows each device has its own heap copy of the vtable, but they all point to the same function inside d3d9.dll / dxgi.dll) and hooks that function:
//   * Microsoft system DLLs are built hot-patchable:  8B FF (mov edi,edi) with 5 spare bytes in front.  We write `jmp hook` into the 5 spare bytes and then
//     swap the 2 bytes `8B FF` for `EB F9` (jmp short back to the spare bytes) with one atomic 16-bit compare-exchange.  The original is simply f+2.
//   * If something else (a Steam/driver overlay) already detoured the function we redirect their jump instead and call their target.
//   * Any other prologue (DXVK's GCC-built 55 89 E5): the slot in the shared static vtable is swapped instead (hook_vtable_slot); without one, not
//     hooked and the panel shows "FPS not available".
// The hook records QueryPerformanceCounter keyed by the device pointer and calls the original.  Everything is wrapped in SEH.
#include "par_ctl.h"
#include "par_overlay_gfx.h"
#include "par_sound.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <intrin.h>
#define COBJMACROS
#define CINTERFACE
#include <d3d11.h>
#include <dxgi.h>

extern void logf_(const char* fmt, ...);

// ---- Direct3D 9 (declared here, d3d9.h is not part of every SDK install)
typedef struct PxD3DPP {
    UINT BackBufferWidth, BackBufferHeight; UINT BackBufferFormat, BackBufferCount; UINT MultiSampleType; DWORD MultiSampleQuality;
    UINT SwapEffect; HWND hDeviceWindow; BOOL Windowed; BOOL EnableAutoDepthStencil; UINT AutoDepthStencilFormat; DWORD Flags;
    UINT FullScreen_RefreshRateInHz; UINT PresentationInterval;
} PxD3DPP;
typedef void* (WINAPI *Direct3DCreate9_t)(UINT);
typedef HRESULT (STDMETHODCALLTYPE *CreateDevice9_t)(void* self, UINT adapter, UINT type, HWND focus, DWORD flags, PxD3DPP* pp, void** dev);
typedef ULONG (STDMETHODCALLTYPE *Release_t)(void* self);
typedef HRESULT (STDMETHODCALLTYPE *Present9_t)(void* self, const RECT* a, const RECT* b, HWND c, const RGNDATA* d);
typedef HRESULT (STDMETHODCALLTYPE *PresentDxgi_t)(void* self, UINT sync, UINT flags);

static Present9_t g_present9;
static PresentDxgi_t g_presentdxgi;
extern void mafia_benchmark_frame(void);
extern void mafia_debris_poll(void);
extern void par_metro_take_frame(void);              // par_metro_take.c: Last Light fire take (opt-in)

// Explicit launcher opt-in, confined to Mafia Classic. A waitable timer yields
// the CPU; no spin loop or system-wide timer-resolution change is needed.
static unsigned g_mafia_fps_limit;
static __declspec(thread) HANDLE t_mafia_timer;
static __declspec(thread) LONGLONG t_mafia_last;
static void mafia_frame_wait(void)
{
    LARGE_INTEGER now, frequency;
    if (!g_mafia_fps_limit || g_ctl->game != PC_GAME_MAFIA) return;
    QueryPerformanceFrequency(&frequency); QueryPerformanceCounter(&now);
    if (!t_mafia_timer) {
        t_mafia_timer = CreateWaitableTimerExW(NULL, NULL, 2 /* high resolution */, TIMER_ALL_ACCESS);
        if (!t_mafia_timer) t_mafia_timer = CreateWaitableTimerW(NULL, FALSE, NULL);
    }
    if (t_mafia_last) {
        LONGLONG period = frequency.QuadPart / g_mafia_fps_limit;
        LONGLONG deadline = t_mafia_last + period;
        LONGLONG remaining = deadline - now.QuadPart;
        if (remaining > 0) {
            LARGE_INTEGER due; due.QuadPart = -(remaining * 10000000 / frequency.QuadPart);
            if (t_mafia_timer && SetWaitableTimer(t_mafia_timer, &due, 0, NULL, NULL, FALSE))
                WaitForSingleObject(t_mafia_timer, INFINITE);
            else Sleep((DWORD)((remaining * 1000 + frequency.QuadPart - 1) / frequency.QuadPart));
        }
        QueryPerformanceCounter(&now);
        // Keep the scheduled deadline to avoid accumulating timer wake-up drift.
        // A slow frame resets pacing instead of triggering a catch-up burst.
        t_mafia_last = now.QuadPart - deadline >= period ? now.QuadPart : deadline;
    } else {
        t_mafia_last = now.QuadPart;
    }
}

static HRESULT STDMETHODCALLTYPE hook_present9(void* self, const RECT* a, const RECT* b, HWND c, const RGNDATA* d)
{
    // the optional overlay (par_overlay_gfx.c) is drawn into the back buffer just before the game's own Present; a fault in it only switches it off
    int main_frame = par_ctl_frame((unsigned)(size_t)self);
    if (main_frame) {
        if (g_ctl->game == PC_GAME_MAFIA) mafia_benchmark_frame();
        par_metro_take_frame();
        par_overlay_frame9();
        if (par_overlay_wanted()) {
            __try { par_overlay_draw9(self); }
            __except (EXCEPTION_EXECUTE_HANDLER) { par_overlay_fault(GetExceptionCode()); }
        }
    }
    HRESULT result = g_present9(self, a, b, c, d);
    if (g_ctl->game == PC_GAME_MAFIA && FAILED(result)) {
        static volatile LONG reported;
        if (!_InterlockedCompareExchange(&reported, 1, 0))
            logf_("par/mafia: D3D9 Present failed (%08lX); these calls do not represent displayed frames", (unsigned long)result);
    }
    if (main_frame && SUCCEEDED(result)) mafia_frame_wait();
    return result;
}
// Forced windowed mode (opt-in: a file "par_window.txt" next to the loader, optionally holding "x y" = window position, default 0 0).
// Done from inside Present, on the game's render thread, once the game has been rendering for a while: leave exclusive fullscreen through DXGI
// itself, then turn the window into an ordinary titled window whose client area is exactly the back buffer (so nothing is scaled).
static int g_win_on, g_win_x, g_win_y;
static volatile LONG g_win_frames, g_win_done;
extern int par_bg_on(void), par_bg_behind(void);                      // par_bg.c: background mode, and another program is in front

// The restyle: SetWindowLongW and SetWindowPos on a window another thread owns wait for that thread to handle the messages they send.
typedef struct WinJob { HWND w; UINT width, height; } WinJob;
static void restyle_window(HWND w, UINT width, UINT height)
{
    if (!IsWindow(w)) return;
    LONG style = (LONG)GetWindowLongW(w, GWL_STYLE);
    style = (style & ~(WS_POPUP | WS_THICKFRAME | WS_MAXIMIZEBOX)) | WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_VISIBLE;
    SetWindowLongW(w, GWL_STYLE, style);
    SetWindowLongW(w, GWL_EXSTYLE, GetWindowLongW(w, GWL_EXSTYLE) & ~WS_EX_TOPMOST);
    RECT r = { 0, 0, (LONG)width, (LONG)height };
    AdjustWindowRectEx(&r, (DWORD)style, FALSE, (DWORD)GetWindowLongW(w, GWL_EXSTYLE));
    int behind = par_bg_behind();                                       // background mode with another program in front: stay behind it, unfocused
    SetWindowPos(w, behind ? HWND_BOTTOM : HWND_NOTOPMOST, g_win_x, g_win_y, r.right - r.left, r.bottom - r.top, SWP_FRAMECHANGED | SWP_SHOWWINDOW | (behind ? SWP_NOACTIVATE : 0));
    logf_("par/window: windowed %ux%u at %d,%d", width, height, g_win_x, g_win_y);
}
static DWORD WINAPI restyle_thread(LPVOID p)
{
    WinJob job = *(WinJob*)p; HeapFree(GetProcessHeap(), 0, p);
    __try { restyle_window(job.w, job.width, job.height); }
    __except (EXCEPTION_EXECUTE_HANDLER) { logf_("par/window: exception %08lX - skipped", GetExceptionCode()); }
    return 0;
}

static void force_windowed(IDXGISwapChain* sc)
{
    DXGI_SWAP_CHAIN_DESC d;
    if (FAILED(IDXGISwapChain_GetDesc(sc, &d)) || !d.OutputWindow || !IsWindow(d.OutputWindow)) return;
    DWORD wpid = 0, wtid = GetWindowThreadProcessId(d.OutputWindow, &wpid);
    if (wpid != GetCurrentProcessId()) return;
    HWND w = d.OutputWindow;
    if (!d.Windowed) {
        HRESULT hr = IDXGISwapChain_SetFullscreenState(sc, FALSE, NULL);
        logf_("par/window: SetFullscreenState(FALSE) -> %08lX", (unsigned long)hr);
    }
    // Presenting from a thread that does not own the window (Metro: Last Light draws its loading screen on its own thread while the window's thread
    // loads the level and later waits for it): restyling here would wait for the window's thread, which waits for this one - the game hung for good
    // (Not responding, 2026-11-19).  A short-lived thread does the waiting instead, and the game carries on.
    if (wtid != GetCurrentThreadId()) {
        WinJob* job = (WinJob*)HeapAlloc(GetProcessHeap(), 0, sizeof(WinJob));
        if (job) {
            job->w = w; job->width = d.BufferDesc.Width; job->height = d.BufferDesc.Height;
            HANDLE h = CreateThread(NULL, 64 * 1024, restyle_thread, job, 0, NULL);
            if (h) { CloseHandle(h); logf_("par/window: presenting thread does not own the window; restyled from a helper thread"); return; }
            HeapFree(GetProcessHeap(), 0, job);
        }
        logf_("par/window: helper thread unavailable - skipped (the window's thread is not the presenting one)");
        return;
    }
    restyle_window(w, d.BufferDesc.Width, d.BufferDesc.Height);
}

// Background mode (par_bgactive.txt, par_bg.c): a window behind other windows can be reported as occluded, and a game that checks stops rendering
// (Last Light makes a DXGI_PRESENT_TEST next to every frame).  There the result becomes S_OK, so the game keeps rendering as if it were visible.
static HRESULT bg_present_result(HRESULT hr)
{
    if (hr != DXGI_STATUS_OCCLUDED) return hr;
    static volatile LONG logged; int bg = par_bg_on();
    if (!_InterlockedCompareExchange(&logged, 1, 0)) logf_("par/fps: Present reported the window as occluded%s", bg ? " - background mode reports it as visible" : "");
    return bg ? S_OK : hr;
}

static HRESULT STDMETHODCALLTYPE hook_presentdxgi(void* self, UINT sync, UINT flags)
{
    // DXGI_PRESENT_TEST only asks whether the window is occluded: nothing is shown and no frame passes.  Many games make one next to every real Present
    // (windowed mode), and counting it doubled the frame rate and halved the frame time (seen in Metro: Last Light, 2026-10-19).
    if (flags & DXGI_PRESENT_TEST) {
        static volatile LONG logged;
        if (!_InterlockedCompareExchange(&logged, 1, 0)) logf_("par/fps: the game makes DXGI_PRESENT_TEST presents (an occlusion check); they are not counted as frames");
        return bg_present_result(g_presentdxgi(self, sync, flags));
    }
    if (par_ctl_frame((unsigned)(size_t)self)) {                              // a frame of the game's main window: the optional overlay is written into the back buffer right before the real Present
        par_metro_take_frame();
        __try {
            unsigned st = par_overlay_status();
            if (st == PC_OVL_NO_DXGI || st == PC_OVL_NO_HOOK) {                   // ruled out (a back buffer that cannot take the card; or the Direct3D 9 hook failed and nothing says yet that
                static unsigned probe_tick;                                      // this is not a Direct3D 9 game): look again now and then, a resize or a mode change can fix the first
                if ((probe_tick++ & 15) == 0) par_overlay_dxgi_probe(self);
            }
            else if (par_overlay_wanted()) par_overlay_draw_dxgi(self, flags);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { par_overlay_dxgi_fault(GetExceptionCode()); }
    }
    if (g_win_on && !g_win_done && InterlockedIncrement(&g_win_frames) == 150) {
        g_win_done = 1;
        __try { force_windowed((IDXGISwapChain*)self); }
        __except (EXCEPTION_EXECUTE_HANDLER) { logf_("par/window: exception %08lX - skipped", GetExceptionCode()); }
    }
    return bg_present_result(g_presentdxgi(self, sync, flags));
}

static int in_module(const char* mod, void* p)
{
    HMODULE m = GetModuleHandleA(mod);
    if (!m) return 0;
    unsigned char* base = (unsigned char*)m; IMAGE_NT_HEADERS32* nt = (IMAGE_NT_HEADERS32*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    return (unsigned char*)p >= base && (unsigned char*)p < base + nt->OptionalHeader.SizeOfImage;
}

// Redirect the function `f` to `hook`; returns the address to call for the original behaviour, or NULL if the prologue is not one we understand.
static int hook_function(unsigned char* f, void* hook, const char* what, void** orig_out)       // *orig_out is set BEFORE the hook goes live
{
    unsigned char* pad = f - 5; DWORD old;
    int pad_free = 1; for (int i = 0; i < 5; ++i) if (pad[i] != 0xCC && pad[i] != 0x90) pad_free = 0;
    if (f[0] == 0x8B && f[1] == 0xFF && pad_free) {                                   // hot-patchable and untouched
        if (!VirtualProtect(pad, 8, PAGE_EXECUTE_READWRITE, &old)) return 0;
        *orig_out = f + 2;
        pad[0] = 0xE9; *(int*)(pad + 1) = (int)((unsigned char*)hook - (pad + 5));
        MemoryBarrier();
        short prev = _InterlockedCompareExchange16((volatile short*)f, (short)0xF9EB, (short)0xFF8B);
        VirtualProtect(pad, 8, old, &old); FlushInstructionCache(GetCurrentProcess(), pad, 8);
        if (prev != (short)0xFF8B) return 0;
        logf_("par/fps: %s hooked (hot-patch at %p)", what, (void*)f);
        return 1;
    }
    unsigned char* jmp = NULL;                                                         // someone else's 5-byte detour: follow it
    if (f[0] == 0xE9) jmp = f;
    else if (f[0] == 0xEB && f[1] == 0xF9 && pad[0] == 0xE9) jmp = pad;               // hot-patched by someone else: jmp short -> jmp rel32
    if (jmp) {
        unsigned char* dest = jmp + 5 + *(int*)(jmp + 1);
        if (!VirtualProtect(jmp, 8, PAGE_EXECUTE_READWRITE, &old)) return 0;
        *orig_out = dest;
        unsigned char patch[8]; memcpy(patch, jmp, 8);
        patch[0] = 0xE9; *(int*)(patch + 1) = (int)((unsigned char*)hook - (jmp + 5));
        LONGLONG oldq = *(volatile LONGLONG*)jmp, newq; memcpy(&newq, patch, 8);
        LONGLONG got = _InterlockedCompareExchange64((volatile LONGLONG*)jmp, newq, oldq);
        VirtualProtect(jmp, 8, old, &old); FlushInstructionCache(GetCurrentProcess(), jmp, 8);
        if (got != oldq) return 0;
        logf_("par/fps: %s hooked (chained behind another detour at %p -> %p)", what, (void*)jmp, (void*)dest);
        return 1;
    }
    logf_("par/fps: %s prologue not understood (%02X %02X %02X %02X %02X %02X) - trying its vtable slot", what, f[0], f[1], f[2], f[3], f[4], f[5]);
    return 0;
}

// Fallback when the function's prologue is not one hook_function understands: swap the method's slot in the object's vtable, if that vtable is a
// static one inside the module (one shared table for every object of the class, so the game's own device / swap chain goes through it too).
// DXVK (Proton, and DXVK installs on Windows) is built with GCC/MinGW: its Present starts 55 89 E5 (push ebp / mov ebp,esp) with no hot-patch pad,
// but its COM vtables are ordinary C++ vtables in d3d9.dll / dxgi.dll's read-only data.  One aligned 4-byte store, nothing in the code is touched.
// Microsoft's d3d9 gives each device its own heap copy of the vtable; that case never gets here (its Present is hot-patchable).
static int hook_vtable_slot(void** vt, int slot, const char* mod, void* hook, const char* what, void** orig_out)
{
    DWORD old; void* cur = vt[slot];
    if (!in_module(mod, (void*)vt) || !in_module(mod, (void*)&vt[slot])) {             // a heap copy: patching it would only catch the dummy object
        logf_("par/fps: %s vtable at %p is not inside %s - FPS not available through it", what, (void*)vt, mod);
        return 0;
    }
    if (cur == hook) return 1;
    if (!VirtualProtect(&vt[slot], sizeof(void*), PAGE_READWRITE, &old)) return 0;
    *orig_out = cur;
    MemoryBarrier();
    void* prev = InterlockedCompareExchangePointer(&vt[slot], hook, cur);
    VirtualProtect(&vt[slot], sizeof(void*), old, &old);
    if (prev != cur) return 0;
    logf_("par/fps: %s hooked (vtable slot %d of the shared %s vtable at %p, original %p)", what, slot, mod, (void*)vt, cur);
    return 1;
}

static HWND make_window(void)
{
    return CreateWindowExA(0, "STATIC", "physx_par_dummy", WS_OVERLAPPED, 0, 0, 16, 16, NULL, NULL, GetModuleHandleA(NULL), NULL);
}

static int hook_d3d9(void)
{
    int ok = 0; HWND w = make_window();
    __try {
        HMODULE m = GetModuleHandleA("d3d9.dll"); if (!m) return 0;
        Direct3DCreate9_t create = (Direct3DCreate9_t)GetProcAddress(m, "Direct3DCreate9"); if (!create || !w) return 0;
        void* d3d = create(32);                                                                // D3D_SDK_VERSION
        if (!d3d) return 0;
        void** vt = *(void***)d3d; CreateDevice9_t cd = (CreateDevice9_t)vt[16];
        PxD3DPP pp; memset(&pp, 0, sizeof(pp)); pp.Windowed = TRUE; pp.SwapEffect = 1; pp.BackBufferFormat = 0; pp.hDeviceWindow = w; pp.BackBufferWidth = 8; pp.BackBufferHeight = 8; pp.BackBufferCount = 1;
        void* dev = NULL;
        HRESULT hr = cd(d3d, 0, 4 /*NULLREF*/, w, 0x20 | 0x100 | 0x800, &pp, &dev);            // no adapter resources, cannot disturb a fullscreen game
        if (FAILED(hr) || !dev) hr = cd(d3d, 0, 1 /*HAL*/, w, 0x20 | 0x800, &pp, &dev);
        if (SUCCEEDED(hr) && dev) {
            void** dvt = *(void***)dev;
            if (in_module("d3d9.dll", dvt[17])) {
                ok = hook_function((unsigned char*)dvt[17], (void*)hook_present9, "IDirect3DDevice9::Present", (void**)&g_present9)
                  || hook_vtable_slot(dvt, 17, "d3d9.dll", (void*)hook_present9, "IDirect3DDevice9::Present", (void**)&g_present9);
            } else logf_("par/fps: D3D9 Present (%p) is not inside d3d9.dll - not hooked", dvt[17]);
            ((Release_t)dvt[2])(dev);
        } else logf_("par/fps: could not create a dummy D3D9 device (hr=%08lX)", (unsigned long)hr);
        ((Release_t)vt[2])(d3d);
    } __except (EXCEPTION_EXECUTE_HANDLER) { logf_("par/fps: exception %08lX while hooking D3D9 - skipped", GetExceptionCode()); ok = 0; }
    if (w) DestroyWindow(w);
    return ok;
}

static int hook_dxgi(void)
{
    int ok = 0; HWND w = make_window();
    __try {
        HMODULE m = LoadLibraryA("d3d11.dll"); if (!m || !w) return 0;
        PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN create = (PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN)GetProcAddress(m, "D3D11CreateDeviceAndSwapChain"); if (!create) return 0;
        DXGI_SWAP_CHAIN_DESC sd; memset(&sd, 0, sizeof(sd));
        sd.BufferCount = 1; sd.BufferDesc.Width = 8; sd.BufferDesc.Height = 8; sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.OutputWindow = w; sd.SampleDesc.Count = 1; sd.Windowed = TRUE;
        IDXGISwapChain* sc = NULL; ID3D11Device* dev = NULL; ID3D11DeviceContext* ctx = NULL; D3D_FEATURE_LEVEL fl;
        HRESULT hr = create(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &sd, &sc, &dev, &fl, &ctx);
        if (FAILED(hr)) hr = create(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &sd, &sc, &dev, &fl, &ctx);
        if (SUCCEEDED(hr) && sc) {
            void** vt = *(void***)sc;
            if (in_module("dxgi.dll", vt[8])) {
                ok = hook_function((unsigned char*)vt[8], (void*)hook_presentdxgi, "IDXGISwapChain::Present", (void**)&g_presentdxgi)
                  || hook_vtable_slot(vt, 8, "dxgi.dll", (void*)hook_presentdxgi, "IDXGISwapChain::Present", (void**)&g_presentdxgi);
            } else logf_("par/fps: DXGI Present (%p) is not inside dxgi.dll - not hooked", vt[8]);
            IDXGISwapChain_Release(sc);
            if (ctx) ID3D11DeviceContext_Release(ctx);
            if (dev) ID3D11Device_Release(dev);
        } else logf_("par/fps: could not create a dummy DXGI swap chain (hr=%08lX)", (unsigned long)hr);
    } __except (EXCEPTION_EXECUTE_HANDLER) { logf_("par/fps: exception %08lX while hooking DXGI - skipped", GetExceptionCode()); ok = 0; }
    if (w) DestroyWindow(w);
    return ok;
}

extern void par_prof_poll(const char* dir, int core_kind);
extern void par_bg_start(const char* dir);
extern int par_is_283(void);
static int g_nofps;

// A Present hook could not be installed.  The overlay is unavailable only if no frame has been counted yet: a frame that came through the other API's hook shows it works.
// (And if one comes later, the status is undone: ovs_frame9 / ovs_dxgi_ok.)
static void hook_failed(const char* why)
{
    g_ctl->fps_state |= 4;
    if (g_ctl->frames_total == 0) par_overlay_unavailable(PC_OVL_NO_HOOK, why);
}

static DWORD WINAPI fps_thread(LPVOID unused)
{
    DWORD seen9 = 0, seenx = 0; int did9 = 0, didx = 0;
    for (;;) {
        Sleep(100);
        g_ctl->clock_ms = par_ctl_now_ms();
        par_prof_poll(g_ctl->dir, par_is_283() || g_ctl->game == PC_GAME_ARKHAM_CITY ? 1 : g_ctl->game == PC_GAME_CRYO ? 2 : 0);   // 2.8.4 keeps the 2.8.3 scene slots (checked against the SDK headers)
        mafia_debris_poll();
        { extern void par_273_timing_poll(void); par_273_timing_poll(); }
        par_overlay_tick();                                              // re-renders the overlay card when it is due (does nothing while the overlay is off)
        if (g_nofps) continue;
        DWORD now = GetTickCount();
        if (!did9 && GetModuleHandleA("d3d9.dll")) {
            if (!seen9) seen9 = now;
            if (now - seen9 > 6000) {                                   // let the game create its own device first
                did9 = 1;
                if (hook_d3d9()) g_ctl->fps_state |= 1;
                else hook_failed("the Direct3D 9 Present hook could not be installed (see the par/fps lines)");
            }
        }
        if (!didx && GetModuleHandleA("dxgi.dll") && (GetModuleHandleA("d3d11.dll") || GetModuleHandleA("d3d10.dll") || GetModuleHandleA("d3d10_1.dll"))) {
            if (!seenx) seenx = now;
            // DXGI only when D3D9 is not what the game renders with (some overlays load dxgi.dll into D3D9 games): no D3D9 frames 15 s after the D3D9 hook
            if (now - seenx > 6000 && (!did9 || (now - seenx > 15000 && g_ctl->frames_total == 0))) {
                didx = 1;
                if (hook_dxgi()) g_ctl->fps_state |= 2;
                else hook_failed("the DXGI Present hook could not be installed (see the par/fps lines)");
            }
        }
    }
    return 0;
}

// In-game hotkeys, polled inside the game process so they work whatever the game does with the keyboard (and whatever integrity level
// the panel runs at): F5 = previous mode, F6 = next mode, Ctrl+Alt+P = toggle, F8 = toggle overlay, F7 = toggle full details, Ctrl+Alt+M = move the overlay to the next place round the screen. Only while a window of THIS process has the focus
// (the panel's own global keys cover the rest). An empty "par_nokeys.txt" next to the loader switches this off (F5 is "quick save" in Metro).
static DWORD WINAPI key_thread(LPVOID unused)
{
    int was5 = 0, was6 = 0, wasp = 0, waso = 0, wasf = 0, wasm = 0;
    DWORD pid = GetCurrentProcessId();
    g_ctl->fps_state |= 32u | 64u | 128u; // Configurable shortcuts; panel defers game-focused presses.
    for (;;) {
        Sleep(15);
        HWND fg = GetForegroundWindow(); DWORD fpid = 0;
        if (fg) GetWindowThreadProcessId(fg, &fpid);
        int mine = fpid == pid;
        int k5 = mine && par_shortcut_down(PK_PREV);
        int k6 = mine && par_shortcut_down(PK_NEXT);
        int kp = mine && par_shortcut_down(PK_TOGGLE);
        int ko = mine && par_shortcut_down(PK_OVERLAY);
        int kf = mine && par_shortcut_down(PK_DETAILS);
        int km = mine && par_shortcut_down(PK_POSITION);
        int enhanced = par_ctl_offers_enhanced(g_ctl);
        int promax = enhanced && par_ctl_offers_promax(g_ctl->game);
        int current = par_ctl_mode_level(g_ctl);                              // (-1 without a hook: no key acts then)
        int want = -1;
        if (g_ctl->hook_ok && !par_ctl_on_gpu(g_ctl) && !g_ctl->benchmark_mode_lock) {
            if (k5 && !was5) want = current > 0 ? current - 1 : 0;
            else if (k6 && !was6) want = current < (promax ? 3 : enhanced ? 2 : 1) ? current + 1 : current;
            else if (kp && !wasp) want = g_ctl->enabled ? 0 : 1;
        }
        was5 = k5; was6 = k6; wasp = kp;
        if (want >= 0 && want != current && !g_ctl->benchmark_mode_lock) {
            // Same order as the panel (Modes.cs Writes): a request is never read as a stronger one halfway.
            // BL2's Adaptive 60 FPS defaults to on in Enhanced and off in Pro Max (Modes.cs AdaptiveDefault); set before the request.
            if (want >= 2 && g_ctl->game == PC_GAME_BL2) g_ctl->bl2_adaptive_mode = want == 2;
            if (want == 3) { g_ctl->enabled = 1; g_ctl->effects_mode = 1; g_ctl->effects_promax = 1; }
            else if (want == 2) { g_ctl->effects_promax = 0; g_ctl->enabled = 1; g_ctl->effects_mode = 1; }
            else { g_ctl->effects_promax = 0; g_ctl->effects_mode = 0; g_ctl->enabled = want != 0; }
        }
        if (ko && !waso) par_overlay_toggle();
        if (kf && !wasf) par_overlay_cycle();
        wasf = kf;
        waso = ko;
        if (km && !wasm) par_overlay_move();                                     // Ctrl+Alt+M: the overlay to the next place round the edge of the screen
        wasm = km;
    }
    return 0;
}

void par_fps_start(void)
{
    static volatile LONG started;
    if (InterlockedExchange(&started, 1)) return;
    g_ctl->fps_state |= 128u; // Configurable shortcuts also supported with par_nokeys.txt present.
    par_sound_init();
    {
        char limit[16]; DWORD n = GetEnvironmentVariableA("PXPAR_MAFIA_FPS_LIMIT", limit, sizeof(limit));
        unsigned fps = n && n < sizeof(limit) ? (unsigned)atoi(limit) : 0;
        if (fps >= 30 && fps <= 240) {
            g_mafia_fps_limit = fps;
            logf_("par/fps: Mafia-only launcher frame limit requested: %u FPS (sleeping wait)", fps);
        }
    }
    par_overlay_init(g_ctl->dir);                                         // optional overlay: par_overlay.txt / PXPAR_OVERLAY / F8
    {   // escape hatch: an empty file "par_nofps.txt" next to the loader switches the Present hooks off (the physics hook is unaffected)
        char p[MAX_PATH * 2]; snprintf(p, sizeof(p), "%spar_nofps.txt", g_ctl->dir);
        if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) {
            logf_("par/fps: par_nofps.txt present - FPS counter (Present hooks) disabled"); g_ctl->fps_state |= 8; g_nofps = 1;
            par_overlay_unavailable(PC_OVL_NO_FPS, "par_nofps.txt switches off the Present hooks the overlay needs");
        }
    }
    {
        char p[MAX_PATH * 2]; snprintf(p, sizeof(p), "%spar_window.txt", g_ctl->dir);
        char profile[8] = {0}; DWORD explicit_profile = GetEnvironmentVariableA("PXPAR_SCENE_WINDOWED", profile, sizeof(profile));
        FILE* f = explicit_profile ? NULL : fopen(p, "r");
        if (explicit_profile && !strcmp(profile,"1")) { g_win_on = 1; g_win_x = g_win_y = 20; }
        if (f) { int x = 0, y = 0; if (fscanf(f, "%d %d", &x, &y) < 2) { x = 0; y = 0; } fclose(f); g_win_on = 1; g_win_x = x; g_win_y = y; logf_("par/window: par_window.txt present - will force windowed mode at %d,%d", x, y); }
    }
    par_bg_start(g_ctl->dir);                                             // optional: par_bgactive.txt keeps the game running in the background (par_bg.c)
    HANDLE h = CreateThread(NULL, 256 * 1024, fps_thread, NULL, 0, NULL);
    if (h) CloseHandle(h);
    {
        char p[MAX_PATH * 2]; snprintf(p, sizeof(p), "%spar_nokeys.txt", g_ctl->dir);
        if (GetFileAttributesA(p) == INVALID_FILE_ATTRIBUTES) {
            HANDLE k = CreateThread(NULL, 64 * 1024, key_thread, NULL, 0, NULL);
            if (k) CloseHandle(k);
            else {g_ctl->fps_state |= 16;logf_("par/keys: main in-game shortcut thread could not start");}
        }
        else { g_ctl->fps_state |= 16; logf_("par/keys: par_nokeys.txt present - main in-game shortcuts disabled"); }
    }
}
