# LinuxFsrEnabler (Temporary KSP Retooled Test Mod)

Temporary Harmony test mod for validating `Retooled.FSR` PR #7 on Linux x64 Vulkan before the private `ksp1retooled` repo removes its Windows-only FSR guard.

- `GameData/LinuxFsrEnabler/LinuxFsrEnabler.dll` — `[KSPAddon(KSPAddon.Startup.Instantly, true)]` test mod (net472)
- `GameData/000_Harmony/0Harmony.dll` — official HarmonyKSP 2.2.1.0 (only copy if `0Harmony.dll` is not already in `GameData/`)
- `src/LinuxFsrEnabler.cs` — full source

To revert, delete `GameData/LinuxFsrEnabler` (and `GameData/000_Harmony` if you added it).
