@echo off
rem build.bat          -> PhysXLoader.dll (release)
rem build.bat debug    -> same plus PhysXLoader.pdb (symbols for crash/hang analysis; embeds the build path, do not ship this one)
call "%~dp0..\tools\vsenv.bat" || exit /b 1
cd /d "%~dp0"
set "CF=" & set "LF="
if /i "%~1"=="debug" (set "CF=/Zi" & set "LF=/DEBUG")
set "RCF="
if exist par_release_version.h set "RCF=/d UX_RELEASE"
rc /nologo %RCF% /fo par_sound.res par_sound.rc || exit /b 1
rem The BL2 demo-take recorder is a local tool (par_bl2_record.inc, not in the public source): built in only where the file exists.
if exist par_bl2_record.inc (set "CF=%CF% /DUX_BL2_RECORDER" & echo Including the local BL2 demo-take recorder.)
cl /nologo /O2 /MT /EHsc /LD /W3 %CF% physx_loader.c par.c par_bl2.c par_bl2_sph.c par_bl2_liquid.cpp par_bl2_ownfluid.cpp par_bl2_ue3.c par_bl2_live.c par_bl2_live_liquid.c par_bl2_live_sparks.c par_bl2_live_embers.c par_bl2_live_player.c par_bl2_scene.c par_me_effects.cpp par_280.c par_273.c par_273_nbr.c par_273_dyn.c par_273_coll.c par_275.c par_275_coll.c par_pool.c par_283_tri.c par_bg.c par_ctl.c par_calls.c par_sound.c par_fps.c par_prof.c mafia_particle_inventory.cpp mafia_debris_sleep.cpp par_metro_take.c par_cloth.c par_bench.c par_overlay.c par_overlay_state.c par_overlay_gfx.c par_overlay_dxgi.c par_sample.c /Fe:PhysXLoader.dll /link /DLL %LF% advapi32.lib user32.lib winmm.lib dinput8.lib dxguid.lib psapi.lib par_sound.res
