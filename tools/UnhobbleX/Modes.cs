// Modes.cs - the panel's mode switch (Original PhysX / UnhobbleX / UnhobbleX+ / UnhobbleX Max; internally Off / Exact / Enhanced / ProMax): which of the modes the connected game offers right now, which one is in effect, what to say under the switch, and what a
// choice writes into the control block.  Pure logic, no controls (so scripts/mode_switch_test.cs runs it on any machine); UnhobbleX.cs paints it (ModeSwitch) and does the writing.
//
// Enhanced (UnhobbleX+): game-specific experimental effects and optimizations.  ProMax (UnhobbleX Max, games that have one): even more effects, plus gameplay
// effects and tools (flight, no-clip, maximum effect counts); stored as effects_promax (0x134) beside effects_mode, so a bridge that only knows effects_mode == 1 still sees Enhanced.
// Enhanced remains available for supported games across menu/loading transitions.
// Bridge readiness affects the status text, not the available choices.
//
// Gpu (NVIDIA GPU PhysX): NVIDIA's own path.  The core picks CPU or GPU once, when the game creates its PhysX SDK, from the NVIDIA Control Panel's PhysX processor, and the
// panel follows that setting: it does not switch processors (keeping a game on the CPU behind the setting's back lost the GPU-only effects the game had chosen).  On the GPU
// the switch shows only Gpu: UnhobbleX has no effect there and only shows and records performance; the CPU modes need the setting on CPU and a game restart.
// ParCtl.physx_processor (0x13C) says what the running game got.
using System;
using System.Globalization;
using System.Collections.Generic;
using System.Text.RegularExpressions;

namespace UnhobbleX
{
    enum PhysMode { Off = 0, Exact = 1, Enhanced = 2, ProMax = 3, Gpu = 4 }

    static class GameId { public const int None = 0, Metro = 1, Borderlands2 = 2, Arkham = 3, MirrorsEdge = 4, Cryostasis = 5, Mafia2 = 6, ArkhamCity = 7, CrazyMachines2 = 8; }               // ParCtl.game (loader/par_ctl.h, PC_GAME_*)
    static class EffectsStatus { public const int Absent = 0, Ready = 1, Active = 2, Failed = 3; }              // ParCtl.effects_status (0xD0): the SDK bridge says what it is doing

    // ParCtl.physx_processor (0x13C, loader/par_ctl.h PC_PROC_*): bit 8 known, bits 0-1 what the SDK got (0 CPU, 1 GPU), bits 4-5 the request it was launched with.
    static class Processor
    {
        public const int Known = 0x100, Gpu = 1, RequestAuto = 0, RequestCpu = 1, RequestGpu = 2;
        public static bool IsKnown(int value) { return (value & Known) != 0; }
        public static bool OnGpu(int value) { return IsKnown(value) && (value & 3) == Gpu; }
        public static int Request(int value) { return (value >> 4) & 3; }
    }

    // Which games can run GPU PhysX on a card with the NVIDIA setting on GPU.  Older cards (RTX 40 and before) run it for every game.  RTX 50 (Blackwell) cards have no 32-bit CUDA, so NVIDIA's
    // driver 591.44 (December 2025) added it back game by game: of ours Arkham City, Borderlands 2, Mafia II, Metro 2033, Metro: Last Light and Mirror's Edge.  Arkham Asylum was announced for
    // early 2026 (not confirmed here), Cryostasis and the Mafia II Public Demo are not on the list; the loader's report of what the game really got (Processor) always decides in the end.
    // Ids are the scene catalog's Game values.
    static class GpuPhysXSupport
    {
        static readonly string[] BlackwellListed = { "ArkhamCity", "BL2", "Mafia2", "Metro2033", "MetroLL", "ME" };
        public static bool IsBlackwell(string gpuName) { return gpuName != null && Regex.IsMatch(gpuName, @"RTX\s*50[0-9]0"); }
        // Whether the setting can put this game on the GPU: always off Blackwell, and on it only for the listed games.  An unknown card name (null) counts as able.
        public static bool CanRun(string gpuName, string game) { return !IsBlackwell(gpuName) || Array.IndexOf(BlackwellListed, game) >= 0; }
    }

    sealed class ModeChoice
    {
        public readonly PhysMode Mode; public readonly string Label, ShortLabel, Caption, Tip;
        public ModeChoice(PhysMode mode, string label, string shortLabel, string caption, string tip) { Mode = mode; Label = label; ShortLabel = shortLabel; Caption = caption; Tip = tip; }
    }

    // What the SDK bridge reports about the enhanced effects besides its status (ParCtl 0xD4 .. 0x110): read only while the bridge is active.
    sealed class EffectsTelemetry
    {
        public int Backend, ActiveCaps, PerfFlags, SpriteModules, GooLods, BatchEmitters, ParameterWrites;
        public float Multiplier, ControllerMs, ApplyMs, SmoothedFrameMs;

        static float Fin(float v) { return float.IsNaN(v) || float.IsInfinity(v) ? 0f : v; }       // the block is written by another process: no NaN in the text

        public string Describe()
        {
            string backend = Backend == 1 ? "CPU" : Backend == 2 ? "GPU" : Backend == 3 ? "hybrid" : "unknown";
            string physx = (ActiveCaps & 8) != 0 ? "CPU PhysX hook enabled" : "CPU PhysX hook unavailable";
            float frameMs = Fin(SmoothedFrameMs);
            string frame = frameMs > 0 ? string.Format("{0:0.0} ms smoothed frame", frameMs) : "frame time pending";
            string gpu = (PerfFlags & 6) == 0 ? "GPU compute/render timing unavailable" : "GPU timing active";
            return string.Format("UnhobbleX Max active · {0} effects · {1}\n{2} sprite modules / {3} goo LODs · {4:0.0}× · {5}\nBridge {6:0.00} ms/tick · apply {7:0.00} ms · last batch {8} emitters / {9} writes · {10}.",
                backend, physx, SpriteModules, GooLods, Fin(Multiplier), frame, Fin(ControllerMs), Fin(ApplyMs), BatchEmitters, ParameterWrites, gpu);
        }
    }

    sealed class ModeView
    {
        public bool Usable;                          // a choice can be made now
        public PhysMode Selected = PhysMode.Off;     // the mode in effect (meaningful when Usable)
        public readonly List<ModeChoice> Choices = new List<ModeChoice>();   // what this game offers now, in this order; never a mode that cannot work
        public string Placeholder = "";              // shown in place of the choices while !Usable
        public string Note = "";                     // under the switch: what the selected mode does, why something is not offered
        public bool Warn;                            // the note reports a problem
        public bool OnGpu;                           // the connected game runs NVIDIA GPU PhysX (its SDK said so)
        public bool RestartPending;                  // the game is on the GPU but the NVIDIA setting now says CPU: it applies at the next launch

        public int IndexOf(PhysMode m) { for (int i = 0; i < Choices.Count; i++) if (Choices[i].Mode == m) return i; return -1; }
        public bool Offers(PhysMode m) { return IndexOf(m) >= 0; }

        public PhysMode Step(int direction)
        {
            int index = IndexOf(Selected);
            if (!Usable || index < 0) return Selected;
            index = Math.Max(0, Math.Min(Choices.Count - 1, index + Math.Sign(direction)));
            return Choices[index].Mode;
        }

        // Availability is a game capability; readiness can change during level travel.
        public static bool OffersEnhanced(int game, int effectsStatus) { return (game == GameId.Borderlands2 || game == GameId.MirrorsEdge || ((game == GameId.Mafia2 || game == GameId.Metro || game == GameId.Arkham || game == GameId.ArkhamCity || game == GameId.Cryostasis) && (effectsStatus == EffectsStatus.Ready || effectsStatus == EffectsStatus.Active))); }

        // Games with a Pro Max step above Enhanced (loader/par_ctl.h par_ctl_offers_promax).
        public static bool OffersProMax(int game) { return game == GameId.MirrorsEdge || game == GameId.Borderlands2; }

        // Borderlands 2's Adaptive 60 FPS request (ParCtl.bl2_adaptive_mode) that choosing m sets first: on for Enhanced, off for Pro Max; -1 = leave it.  The checkbox can change it afterwards in both.
        public static int AdaptiveDefault(int game, PhysMode m) { return game != GameId.Borderlands2 ? -1 : m == PhysMode.Enhanced ? 1 : m == PhysMode.ProMax ? 0 : -1; }

        // The control block values a choice stands for.
        public static void Request(PhysMode m, out int enabled, out int effectsMode) { int promax; Request(m, out enabled, out effectsMode, out promax); }
        public static void Request(PhysMode m, out int enabled, out int effectsMode, out int promax)
        {
            enabled = m == PhysMode.Off || m == PhysMode.Gpu ? 0 : 1;
            effectsMode = m == PhysMode.Enhanced || m == PhysMode.ProMax ? 1 : 0;
            promax = m == PhysMode.ProMax ? 1 : 0;
        }

        // The writes a choice makes, in order, as (offset, value) pairs.  The SDK bridge acts on "enabled and effects_mode == 1" and, when there is no such request, clears effects_mode itself.  So a request
        // is made with enabled already set (Enhanced writes enabled first) and withdrawn with effects_mode first: the pair never reads (enabled 0, effects_mode 1) halfway, which the bridge would undo.
        // Pro Max is set last and withdrawn first, so a weaker request never reads as Pro Max on the way.
        public static KeyValuePair<int, int>[] Writes(PhysMode m, int enabledOffset, int effectsModeOffset, int promaxOffset)
        {
            int enabled, effects, promax; Request(m, out enabled, out effects, out promax);
            var en = new KeyValuePair<int, int>(enabledOffset, enabled);
            var fx = new KeyValuePair<int, int>(effectsModeOffset, effects);
            var pm = new KeyValuePair<int, int>(promaxOffset, promax);
            return m == PhysMode.ProMax ? new[] { en, fx, pm } : m == PhysMode.Enhanced ? new[] { pm, en, fx } : new[] { pm, fx, en };
        }

        const string OriginalDescription = "Stock PhysX (single-threaded). Runs the original, unmodified physics engine.";
        const string ExactDescription = "Multithreaded CPU PhysX with stock effects. The physics give the same results as the original wherever this has been tested.";
        const string MaxFlight = "Hold the configured rise key to take off in no-clip flight. Flight controls are under Extra settings > Keyboard shortcuts.";
        const string MirrorsEdgeMaxDescription = "UnhobbleX Max (Mirror's Edge): extra glass on door barges and takeoffs, plus glass, concrete and sparks on punches. Hold Left Click to keep punching. Choosing another mode lands you and restores collision. " + MaxFlight;

        static ModeChoice OffChoice() { return new ModeChoice(PhysMode.Off, "1 · Original PhysX", "1 · Original", "the game's own", OriginalDescription); }
        static ModeChoice ExactChoice() { return new ModeChoice(PhysMode.Exact, "2 · UnhobbleX", "2 · UnhobbleX", "Threaded CPU PhysX", ExactDescription); }
        static ModeChoice EnhancedChoice(int game)
        {
            string detail = game == GameId.ArkhamCity ? "Optimizes dense smoke and cloth physics for higher FPS. Cape motion and smoke density may look slightly different during heavy combat."
                : game == GameId.Arkham ? "Reduces cloth solver passes to save CPU time. Capes may appear slightly softer or tear differently."
                : game == GameId.Mafia2 ? "Optimizes coat cloth and puts settled rubble to sleep until disturbed, freeing up CPU time during shootouts."
                : game == GameId.Metro ? "Puts settled fluid and debris particles to sleep until disturbed, reducing CPU load in prolonged combat."
                : game == GameId.Cryostasis ? "Simplifies fluid particle interactions and culls older droplets under heavy load for smoother water effects."
                : game == GameId.MirrorsEdge ? "Multithreads standard particle and glass collisions. Switch to UnhobbleX Max for extra combat debris and flight."
                : "Keeps stock particle counts while running a lighter fluid simulation for acid and slag. Under heavy load it lowers fluid detail to keep the frame rate up.";
            return new ModeChoice(PhysMode.Enhanced, "3 · UnhobbleX+", "3 · UnhobbleX+", "Experimental", "UnhobbleX+ (experimental). " + detail);
        }

        static ModeChoice GpuChoice() { return new ModeChoice(PhysMode.Gpu, "PhysX: GPU", "GPU PhysX", "on your graphics card", "PhysX runs on your graphics card, set in NVIDIA Control Panel. " + GpuNoEffect); }

        // What the GPU view says (Live monitor note, Test scenes, Benchmarks): UnhobbleX does nothing on GPU PhysX.
        public const string GpuNoEffect = "UnhobbleX shows and records performance here. To speed PhysX up with UnhobbleX, set the PhysX processor to CPU in NVIDIA Control Panel and restart the game.";

        static ModeChoice ProMaxChoice(int game)
        {
            string detail = game == GameId.Borderlands2
                ? "UnhobbleX Max (Borderlands 2): maximum particles by default, with adaptive detail off, plus unlimited ammo and grenades. Other modes restore ammo use and movement. " + MaxFlight
                : MirrorsEdgeMaxDescription;
            return new ModeChoice(PhysMode.ProMax, "4 · UnhobbleX Max", "4 · Max", "effects + tools", detail);
        }

        // connected: a game (or the demo) is connected.  hookOk .. effectsStatus: ParCtl.hook_ok, game, enabled, effects_mode, effects_status.  tele: ParCtl 0xD4 .. 0x110, or null.  effectsPromax: ParCtl.effects_promax.
        // processor: ParCtl.physx_processor.  gpuSetting: the NVIDIA Control Panel's PhysX processor is a graphics card (null: no NVIDIA driver).  fileRequest: the game's
        // physx_processor.txt (no longer used: kept for callers).  gpuName: the card the NVIDIA setting names, for the note.
        public static ModeView From(bool connected, bool hookOk, int game, int enabled, int effectsMode, int effectsStatus, EffectsTelemetry tele, int effectsPromax = 0,
                                    int processor = 0, bool? gpuSetting = null, int fileRequest = -1, string gpuName = null)
        {
            var v = new ModeView();
            if (!connected)
            {
                v.Placeholder = "Waiting for a game";
                v.Note = "Set up in Games / install, then launch. Connects automatically.";
                return v;
            }
            if (!hookOk && !Processor.OnGpu(processor))         // (on the GPU the game runs NVIDIA's current core, which the CPU hook need not know)
            {
                v.Placeholder = "PhysX hook not active";
                v.Note = "Waiting for the game's PhysX core. If this persists, check physx_loader.log for an unsupported build or setup error.";
                return v;
            }
            v.Usable = true;
            v.OnGpu = Processor.OnGpu(processor);
            string card = string.IsNullOrEmpty(gpuName) ? "" : " (" + gpuName + ")";
            if (v.OnGpu)
            {
                v.Choices.Add(GpuChoice());
                v.Selected = PhysMode.Gpu;
                v.RestartPending = gpuSetting == false;
                v.Note = "PhysX runs on your graphics card" + card + ".\n"
                       + (v.RestartPending ? "The NVIDIA setting is now CPU: restart the game to use UnhobbleX. Until then UnhobbleX only shows and records performance." : GpuNoEffect);
                return v;
            }
            bool offered = OffersEnhanced(game, effectsStatus);
            v.Choices.Add(OffChoice()); v.Choices.Add(ExactChoice());
            bool proMax = offered && OffersProMax(game);
            if (offered) v.Choices.Add(EnhancedChoice(game));
            if (proMax) v.Choices.Add(ProMaxChoice(game));
            v.Selected = enabled == 0 ? PhysMode.Off : (effectsMode == 1 && offered ? (effectsPromax == 1 && proMax ? PhysMode.ProMax : PhysMode.Enhanced) : PhysMode.Exact);

            string extra = "";
            if (game == GameId.Borderlands2 && effectsStatus != EffectsStatus.Ready && effectsStatus != EffectsStatus.Active)
            {
                if (effectsStatus == EffectsStatus.Failed) { extra = "UnhobbleX+ effects stopped with an error and the original effects are back. Restart the game to try again."; v.Warn = true; }
                else extra = "UnhobbleX+ effects start once you are in a level. If they never do, this BL2 build may not be supported: see physx_loader.log.";
            }
            if (game == GameId.MirrorsEdge && v.Selected == PhysMode.ProMax && effectsStatus != EffectsStatus.Ready && effectsStatus != EffectsStatus.Active)
            {
                if (effectsStatus == EffectsStatus.Failed) { extra = "The experimental glass bridge stopped with an error. Restart the preview to retry."; v.Warn = true; }
                else extra = "If the glass action bridge stays unavailable in a level, use Update under Games / install and restart Mirror's Edge.";
            }
            switch (v.Selected)
            {
                case PhysMode.Off:
                    v.Note = OriginalDescription;
                    break;
                case PhysMode.Exact:
                    v.Note = ExactDescription;
                    break;
                default:
                    v.Note = game == GameId.ArkhamCity
                        ? string.Format(CultureInfo.InvariantCulture, "UnhobbleX+ (experimental): simplifies dense smoke interactions and reduces cloth update frequency when frame rate allows. Cloth solver budget: {0:0}%. Smoke and cloth motion and physics-dependent gameplay can change.\n{1}", (tele != null ? tele.Multiplier : .7f)*100, effectsStatus == EffectsStatus.Active ? "Cloth active. Authored iterations are restored after each step." : "Waiting for the next cloth step.")
                        : game == GameId.Arkham
                        ? string.Format(CultureInfo.InvariantCulture, "UnhobbleX+ adaptive cloth: {0:0}% iteration budget, 60 FPS target. Native contacts, attachments and update timing retained.\n{1}", (tele != null ? tele.Multiplier : .7f)*100, effectsStatus == EffectsStatus.Active ? "Active; authored iterations restored after every step." : "Waiting for the next cloth step.")
                        : game == GameId.Mafia2
                        ? string.Format(CultureInfo.InvariantCulture, "UnhobbleX+ adaptive cloth and settled debris: {0:0}% cloth budget target, 60 FPS target. Resting debris sleeps collision work; native support rechecks every 0.1 s.\n{1}", (tele != null ? tele.Multiplier : .7f)*100, effectsStatus == EffectsStatus.Active ? "Active; authored iterations restored after every step." : "Waiting for the next cloth step.")
                        : game == GameId.MirrorsEdge
                        ? (v.Selected == PhysMode.ProMax
                            ? (effectsStatus == EffectsStatus.Active ? MirrorsEdgeMaxDescription : "UnhobbleX Max: waiting for the glass action bridge.")
                            : "UnhobbleX+: threaded CPU PhysX with stock effects and particle budgets. UnhobbleX Max enables extra action effects.")
                        : game == GameId.Cryostasis
                        ? "UnhobbleX+ (experimental): the water leaves out its farthest SPH neighbours. Water motion can differ slightly."
                        : game == GameId.Metro
                        ? "UnhobbleX+: settled fluid particles skip repeated mesh collisions, with regular support checks. Moving and disturbed particles resume normal collisions."
                        : game == GameId.Borderlands2 && v.Selected == PhysMode.Enhanced
                        ? (effectsStatus == EffectsStatus.Active
                            ? "UnhobbleX+: original particle budgets with optimized goo physics." +
                                (tele == null ? "" : string.Format(CultureInfo.CurrentCulture, "\nBridge {0:0.00} ms/tick.", tele.ControllerMs))
                            : "UnhobbleX+: waiting for the optimized goo physics bridge.")
                        : effectsStatus == EffectsStatus.Active
                        ? (tele != null ? tele.Describe() : "Maximum particles and simpler goo physics are active.")
                        : "Waiting for the game to apply maximum particles and simpler goo physics.";
                    break;
            }
            if (game == GameId.Borderlands2 && v.Selected == PhysMode.ProMax) v.Note = "UnhobbleX Max: unlimited ammo and grenades. " + MaxFlight + "\n" + v.Note;
            if (v.Selected < PhysMode.Enhanced && game == GameId.Borderlands2 && effectsStatus == EffectsStatus.Active) v.Note += "\nRestoring the original effects…";   // the bridge has been asked to, and has not finished
            if (extra.Length > 0) v.Note += "\n" + extra;
            if (gpuSetting == true && Processor.IsKnown(processor))
                v.Note += GpuPhysXSupport.IsBlackwell(gpuName)
                    ? "\nNote: RTX 50-series cards only support GPU PhysX in select games. Games outside NVIDIA's list run PhysX on the CPU, so UnhobbleX works here."
                    : "\nThe NVIDIA setting asks for GPU PhysX" + card + ", but this game created its PhysX on the CPU (the game's own PhysX option, or the setting changed after the game started: a restart then puts it on the GPU, where UnhobbleX has no effect).";
            return v;
        }

        // True when `now` differs from `before` only in the numbers in it (with every number written as '#' the two texts are the same): the figures the bridge keeps updating.  The panel then shows the
        // new text at most once a second (the digits would blur, and the label would repaint at every refresh); any other change, a word, a line, is shown at once.
        static readonly Regex Number = new Regex("[0-9]+([.,][0-9]+)?", RegexOptions.CultureInvariant);
        public static bool OnlyNumbersChanged(string before, string now)
        {
            if (before == null || now == null || before == now) return false;
            return Number.Replace(before, "#") == Number.Replace(now, "#");
        }

        // Same switch (what it draws), whatever the note says: the control repaints only when this is false.
        public bool SameSwitch(ModeView o)
        {
            if (o == null || Usable != o.Usable || Selected != o.Selected || Choices.Count != o.Choices.Count || Placeholder != o.Placeholder) return false;
            for (int i = 0; i < Choices.Count; i++) if (Choices[i].Mode != o.Choices[i].Mode || Choices[i].Tip != o.Choices[i].Tip) return false;   // the tip names the game's effects
            return true;
        }
    }
}
