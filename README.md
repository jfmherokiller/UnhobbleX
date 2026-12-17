<p align="center"><img src="assets/readme/banner.webp" width="100%" alt="UnhobbleX: the UnhobbleX box sends work down eight lanes to eight busy CPU cores. Multithreaded CPU PhysX, up to 32 cores."></p>

<p align="center"><img src="https://img.shields.io/badge/licence-MIT-2ea043?style=flat-square&labelColor=1f2328" alt="Licence: MIT"> <img src="https://img.shields.io/badge/platform-Windows-2ea043?style=flat-square&labelColor=1f2328" alt="Platform: Windows"> <img src="https://img.shields.io/badge/physics-CPU%20only-2ea043?style=flat-square&labelColor=1f2328" alt="Physics: CPU only"></p>

<p align="center"><a href="#install">Install</a> · <a href="#supported-games">Supported games</a> · <a href="#modes-and-controls">Modes and controls</a> · <a href="#faq">FAQ</a> · <a href="#troubleshooting">Troubleshooting</a></p>

<p align="center"><img src="assets/readme/results.webp" width="100%" alt="Frame rates at the same moment of the same scene, Original PhysX against UnhobbleX. Metro: Last Light 16 against 245 fps (NVIDIA GPU PhysX 228). Metro 2033 15 against 133. Mafia II Classic 16 against 60 (UnhobbleX+ 90). Borderlands 2 37 against 73 (UnhobbleX+ 111). Cryostasis 11 against 125 (UnhobbleX+ 145)."></p>

<p align="center"><a href="https://www.youtube.com/watch?v=Ij-DpQiO3Fw"><img src="assets/readme/video.webp" width="100%" alt="Watch the video on YouTube: Fixing the single core problem in PhysX"></a></p>

Many PhysX games from around 2010 run all their CPU physics effects, such as debris, fluids and cloth, on a single core. In heavy scenes that one core holds the whole game back. UnhobbleX spreads the same physics across your other cores, with the same effects. [Watch the video](https://www.youtube.com/watch?v=Ij-DpQiO3Fw) for the whole story.

**[Download the latest release](https://github.com/villevu/UnhobbleX/releases/latest)** (Windows 10/11)

This tool is a work in progress. So far I have been testing it on my Intel iGPU laptop and my very old AMD PC (Phenom X3 + HD 4650), along with my main PC with Ryzen + Nvidia, so far everything seems to work.


## Install

1. Download the Windows ZIP from the [Releases page](https://github.com/villevu/UnhobbleX/releases), extract it and run **UnhobbleX.exe**. Keep the `UnhobbleX-files` folder next to it: it holds the PhysX loader, the test scenes and the mini-game. You don't need the source code, a compiler or Python.
2. **On an NVIDIA card, set the PhysX processor to CPU** in NVIDIA Control Panel. The tool can detect GPU mode as well but can't speed it up, only display data, useful for benchmarking though.
3. Close any running games and open **Games / install**. Steam installs are found automatically, and GOG and Epic ones should be too, although that hasn't been tested on real installs yet. For anything else, use **Browse for Game Folder...**.
4. Pick the setup action for each game, review the changes, and confirm. Setup backs up the original loader, adds a private PhysX runtime where needed, and enables PhysX effects if it can find the game's config.
5. Make sure PhysX effects are enabled in the game, then hit **Play** or launch it normally. The panel connects automatically: **Ready to play** means the files are in place, and **Working** means parallel physics has been detected.

UnhobbleX needs Windows, .NET Framework 4.x and Windows PowerShell. So far I've tested on Win10 and 11.

**Just installed the game?** You may need to start it once so it writes its settings, close it, then press **Rescan Games**. If the panel can't read the effects setting, check it in the game. Borderlands 2 needs PhysX Effects on Medium or High, Metro needs Advanced PhysX on, Mafia II needs APEX PhysX on Medium or High, and the Arkham games need PhysX on Normal or High.

**Borderlands 2's PhysX option greyed out?** The game locks it when PhysX runs on the CPU, on any graphics card. The panel should set it for you when you set the game up or press **Turn effects on**, with the game closed. By hand: in `Documents\My Games\Borderlands 2\WillowGame\Config\WillowEngine.ini`, set `PhysXLevel=2` (High; 1 is Medium). On an NVIDIA card you can also switch the PhysX processor to the GPU for a moment, change the option in the game, then switch back to CPU.

## Supported games

UnhobbleX only patches PhysX builds it recognizes. Unsupported builds are left untouched (check the Games tab or `physx_loader.log` for details). Different editions or patches can ship different PhysX DLLs, so check the Games tab for your specific install.

| Game | What it speeds up, and how well it's tested |
| --- | --- |
| Borderlands 2 (Steam) | Mostly done, some features are still wip, such as further cloth optimizations. |
| Metro 2033 (original Steam edition) | Works, though Redux isn't supported yet. |
| Metro: Last Light (original) | Works, though Redux isn't supported yet. |
| Batman: Arkham Asylum GOTY (Steam) | Particle/fluid collision and cloth. Uses the bundled PhysX. |
| Batman: Arkham City GOTY (Steam) | Particle/fluid collision, SPH, and cloth. UnhobbleX+ simplifies dense smoke and lowers cloth update rate (experimental). |
| Mafia II Classic (Steam) | Particles and cloth on the bundled 2010 PhysX build. |
| Mafia II Public Demo (Steam) | Same 2010 PhysX build as Mafia II Classic. |
| Mirror's Edge | Mostly works, though some frame spikes still. |
| Cryostasis Tech Demo | Particle/fluid collision and SPH on supported PhysX 2.7.3 builds. |
| Crazy Machines 2 (Steam) | Fluid particle collision threaded, plus exact CRC/floor speed-ups, on the PhysX 2.7.5.22 core (PhysX System Software 9.09.1112). The game must be pinned to that core by hand for now (`UnhobbleX_PhysX\v2.7.5\`); the panel does not set it up yet. Loader only. |

For games that use the system-wide PhysX (Metro 2033, Mafia II, Arkham Asylum, Cryostasis), setup unpacks a private copy from the PhysX installer that came with the game, so everyone runs the same build. It doesn't install anything system-wide. Running on a PC that has never had PhysX installed hasn't been fully tested much yet.

### What UnhobbleX does 

The UnhobbleX mode (called Exact internally) tries to give the same physics results as the original. Originally I started this project just to see how far I could actually push PhysX with actual multithreading while retaining all the original math and systems otherwise. In a real game, though, a higher frame rate changes the time steps, so effects can land differently from one run to the next.

The Batman games are still a bit WIP—most effects work well, though there are still some frame spikes that need more investigation. Also in Arkham Asylum, UnhobbleX intentionally wakes cloths that the game leaves frozen in mid-air on CPU PhysX (looks like a bug in the original implementation). An empty `par_noclothwake.txt` next to the loader turns that off.

## Modes and controls

<p align="center"><img src="assets/readme/panel.webp" width="100%" alt="The UnhobbleX control panel. Live monitor: Metro: Last Light in UnhobbleX mode at about 200 fps, dropping to about 15 fps while switched to Original PhysX, with every CPU core busy and the physics step time. Games / install: eight supported games, each ready with Play and Details buttons. Test scenes: a list of Borderlands 2 scenes with a launch button. Mini-game: a physics arena with its menu for choosing single-threaded or multithreaded physics."></p>

| Mode | What it does |
| --- | --- |
| **1 · Original PhysX** | Stock single-threaded PhysX, unmodified. |
| **2 · UnhobbleX** | Multithreaded CPU PhysX with stock visuals and physics behavior. |
| **3 · UnhobbleX+** | Experimental, and different per game. Borderlands 2 runs some effects more cheaply. Mafia II and both Arkham games get adaptive cloth; Arkham City also optimizes smoke and cloth further. Metro: Last Light and Mafia II use adaptive particle sleeping when not moving. Cryostasis water uses fewer neighbours, though the fluid particles systems are still a bit wip. |
| **4 · UnhobbleX Max** | Currently supported in Borderlands 2 and Mirror's Edge. Borderlands 2 gets maximum particles, unlimited ammo/grenades, and flight/no-clip. Mirror's Edge gets extra glass effects + sparks on punches and barges (useful for testing), plus flight/no-clip. Best to keep this mode to single-player. |

| Key | Action |
| --- | --- |
| F5 / F6 | Previous / next mode |
| F8 | Show or hide the overlay |
| F7 | Switch the overlay between simple and full modes |

<details>
<summary><b>More about shortcuts, flight and threads</b></summary>

You can change the keys in **Live monitor → Extra settings → Keyboard shortcuts**: click a key to rebind it (Esc cancels), turn actions on or off, or reset them. Optional extras include Off / Exact (try Ctrl+Alt+P) and overlay position (Ctrl+Alt+M).

**Flight in UnhobbleX Max:** hold Space for a second to take off and rise, C to go down, Shift to boost, Ctrl to land, WASD to move. Flight has its own on/off switch and rebindable keys, and only works in Max with the game in focus.

Shortcuts are saved per Windows user and reach a running game within about half a second, even with the panel closed, as long as the game's loader is up to date (update it on Games / install and restart the game). **Enable panel shortcuts** turns the panel's global hotkeys on or off. To turn off the in-game keys entirely, put an empty `par_nokeys.txt` next to the installed loader. The game still sees the keys too: F5 is also Quick Save in Metro 2033.

**Threads.** The default is 12 physics threads on an 8-core / 16-thread CPU and 8 on other CPUs; the Metro games and Cryostasis start at 12 on any CPU that has that many. It's a good starting point, not always the fastest. Your own choice is kept. The limit is 32 threads, capped at what your CPU has. Windows decides where the threads run; there's no special handling for hybrid cores, X3D cache, NUMA or very large workstations. UnhobbleX runs on Intel and AMD x86 CPUs, including 64-bit Windows running these 32-bit games.

**Measuring.** Live monitor shows frame times and physics load. To compare, use the same effects-heavy scene and settings in Original PhysX and UnhobbleX, a few times each. Frame rates vary a lot between fights, so repeat the same scene when benchmarking if you need reliable results.

Files, scripts and logs still use the internal mode names off, exact, enhanced and promax.

</details>

## FAQ

**Does it change how my games look?** Not in **UnhobbleX** mode—effects and physics behavior match stock. **UnhobbleX+** and **UnhobbleX Max** can look different.

**What does it change on my PC?** Setup puts its own PhysX loader in the game's folder after backing up the original, and adds a private copy of the game's PhysX where needed. Nothing is installed system-wide, and **Remove UnhobbleX** puts the original loader back. Everything else UnhobbleX keeps (settings, benchmark runs) stays in an `UnhobbleX-data` folder next to UnhobbleX.exe.

**Do I need an NVIDIA card?** No. UnhobbleX speeds up PhysX running on the CPU. So it should work on anything, Intel, AMD, Nvidia, etc.

**Is it safe to use online?** These are older games, and as far as I know none of them use competitive anti-cheat. UnhobbleX Max gives you unlimited ammo and flight, so maybe don't use it in co-op with other people.

**Why does Windows warn about the download?** The builds aren't signed (I'm cheap). Download only from the Releases page and check the ZIP against `SHA256SUMS.txt` (see Troubleshooting). If it matches and Windows says "Windows protected your PC", click **More info**, then **Run anyway**. You only need to do this once.

## Extras

**Borderlands 2:** once set up, choose **3 · UnhobbleX+** or **4 · UnhobbleX Max** in Live monitor when you're in a level. If an earlier version installed a Mode 3 effects mod, **Update** removes it (the shared BL2 mod SDK and your other mods stay).

**Mirror's Edge:** setup also installs its experimental effects bridge and glass package for the recognized executable. UnhobbleX Max adds the action effects and flight.

**Mini-game:** the fifth tab is a small first-person physics playground I had originally built a long time ago in Blender's Game Engine, for a small demo game on my YouTube when I made [my first video about the problems with PhysX](https://www.youtube.com/watch?v=WtfTqV2ZPO0). This new version is much improved though. Play it in the tab or in its own window. F11 toggles full screen. It runs on the open-source Jolt physics library (original was Bullet physics) plus this project's own threaded water and cloth, so it doesn't need PhysX. It comes in the `UnhobbleX-files` folder.

**Test scenes and Benchmarks:** repeatable testing runs. You don't need them to play. Some are experimental or need an existing save. They temporarily swap game files and settings and restore them on exit, so let a run finish cleaning up before starting another. Recording benchmark video needs ffmpeg.

**Mirror's Edge test scenes:** these start at the game's main menu, so you load the chapter and checkpoint yourself. To start them right at the checkpoint and to run the flyby benchmark, save [me_quick_launch.ps1](https://github.com/villevu/UnhobbleX/blob/main/tools/me_quick_launch.ps1) into the `UnhobbleX-files\tools` folder. It isn't in the download because it briefly edits the game's start-up code in memory so the game accepts a starting map, and some antivirus programs flag that.

## Update and remove

**Update:** close your games, extract the newer ZIP over your UnhobbleX folder (your `UnhobbleX-data` folder stays), run UnhobbleX.exe and use **UnhobbleX update** or the actions on the Games page.

**Remove:** close the game and choose **Details → Remove UnhobbleX**. This restores the original loader (or removes the one UnhobbleX added), along with the private PhysX copies and bridges it installed. Shared SDKs and other mods are left alone. PhysX effects that setup turned on stay on; the previous settings files are kept next to them as `.unhobblex.bak` if you want to go back.

**Remove completely:** press **Remove all** on the Games page first, then delete the UnhobbleX folder. UnhobbleX keeps nothing in AppData or the registry. In the game folders, Remove leaves only its backup of the original loader (`PhysXLoader.dll.orig`) and the `.unhobblex.bak` settings copies. If you set PhysX to the CPU for UnhobbleX, you can switch it back in NVIDIA Control Panel.

Steam's Verify can replace the loader with the original; just run setup again afterwards. If setup reports a failure, don't assume it worked: check that game's row, then retry, update or remove.

## Troubleshooting

| Problem | Try this |
| --- | --- |
| Windows won't let it write to the game folder | Close the game, accept the offer to restart as administrator, and retry. |
| Panel says "NVIDIA GPU PhysX" | The game is running PhysX on the graphics card, where UnhobbleX does nothing. Set the PhysX processor to CPU in NVIDIA Control Panel and restart the game. |
| No speed-up or no parallel activity | Turn on PhysX effects, set PhysX to CPU on NVIDIA, and go somewhere that actually uses them. Check the game's row and the loader log. |
| Unsupported build | The game's row explains why. Don't copy PhysX files from another game; new builds need their own support. |
| An effect is waiting or stopped | Borderlands 2: update its setup and restart. Mirror's Edge: check the executable is supported and update setup. Use mode 2 in the meantime. |
| Setup failed or was interrupted | The original backups are kept. Read the error, then retry or remove. Steam Verify can repair game files; run setup again after. |
| Windows warns about an unsigned download | Builds aren't code-signed yet (see FAQ). Make sure you downloaded from the Releases page and verify the ZIP with `Get-FileHash -Algorithm SHA256` against `SHA256SUMS.txt` rather than disabling Windows protection. |

When reporting a problem, include the UnhobbleX version, game and edition, mode, the error or row text, your effects settings and steps to reproduce. `physx_loader.log` is next to the installed loader. Logs and screenshots can contain local paths or player names, so look them over before sharing. Please don't upload saves or game files.

## Building from source

Building, tests and releases are covered in [DEVELOPMENT.md](DEVELOPMENT.md).

## License

The project's code is MIT-licensed: [LICENSE](LICENSE). Third-party notices (the overlay font's Bitstream/DejaVu licence, the Stanford Bunny credit and Jolt Physics' MIT licence) are in [one file](loader/par_overlay_font.LICENSE.txt), shipped in the package as `THIRD_PARTY_NOTICES.txt`.

UnhobbleX isn't affiliated with NVIDIA or any game publisher. It patches your own installed PhysX in memory; no NVIDIA SDK or game files are included.