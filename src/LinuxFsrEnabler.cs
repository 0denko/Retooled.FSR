using System;
using System.Collections;
using System.Collections.Generic;
using System.Linq;
using System.Reflection;
using System.Reflection.Emit;
using System.Runtime.InteropServices;
using System.Text;
using HarmonyLib;
using UnityEngine;

namespace LinuxFsrEnabler
{
    /// <summary>
    /// Temporary test mod for validating Retooled.FSR on Linux x64 Vulkan before the private
    /// ksp1retooled repo removes its Windows-only FSR platform guard.
    /// </summary>
    [KSPAddon(KSPAddon.Startup.Instantly, true)]
    public sealed class LinuxFsrEnabler : MonoBehaviour
    {
        private const string Tag = "[LinuxFsrEnabler]";

        private static readonly MethodInfo AppGetPlatform =
            typeof(Application).GetProperty("platform", BindingFlags.Public | BindingFlags.Static)?.GetGetMethod();

        private static readonly MethodInfo SysInfoGetOsFamily =
            typeof(SystemInfo).GetProperty("operatingSystemFamily", BindingFlags.Public | BindingFlags.Static)?.GetGetMethod();

        private static readonly MethodInfo RuntimeInfoIsOsPlatform =
            typeof(RuntimeInformation).GetMethod("IsOSPlatform", BindingFlags.Public | BindingFlags.Static, null, new[] { typeof(OSPlatform) }, null);

        private static readonly MethodInfo OsGetPlatform =
            typeof(OperatingSystem).GetProperty("Platform", BindingFlags.Public | BindingFlags.Instance)?.GetGetMethod();

        private static readonly MethodInfo FakeIsOsPlatformMethod =
            typeof(LinuxFsrEnabler).GetMethod(nameof(FakeIsWindowsPlatform), BindingFlags.NonPublic | BindingFlags.Static);

        private static readonly MethodInfo FakeEnvOsPlatformMethod =
            typeof(LinuxFsrEnabler).GetMethod(nameof(FakeEnvPlatformId), BindingFlags.NonPublic | BindingFlags.Static);

        private static bool initialized;

        private Type fsrContextType;
        private Type gameSettingsType;
        private Type aaModeEnumType;
        private int fsrModeValue = 7;
        private bool versionsLogged;
        private bool modeForced;
        private bool postCheckLogged;
        private int frameCount;
        private int forcedAtFrame;

        private void Awake()
        {
            if (initialized)
            {
                Destroy(gameObject);
                return;
            }
            initialized = true;
            DontDestroyOnLoad(gameObject);

            try
            {
                string gfxType = ReadGraphicsDeviceType();
                Debug.Log($"{Tag} Starting on platform={Application.platform}, osFamily={SystemInfo.operatingSystemFamily}, gfx={gfxType}, gpu={SystemInfo.graphicsDeviceName}");

                bool isLinux = Application.platform == RuntimePlatform.LinuxPlayer
                    || SystemInfo.operatingSystemFamily == OperatingSystemFamily.Linux;
                if (!isLinux)
                {
                    Debug.Log($"{Tag} Not running on Linux; disabling.");
                    Destroy(gameObject);
                    return;
                }

                if (!string.Equals(gfxType, "Vulkan", StringComparison.OrdinalIgnoreCase))
                {
                    Debug.LogWarning($"{Tag} Graphics API is '{gfxType}' (not Vulkan); skipping FSR bypass.");
                    Destroy(gameObject);
                    return;
                }

                Assembly gameAsm = FindAssembly("Assembly-CSharp");
                Assembly fsrAsm = FindAssembly("Retooled.FSR");
                Debug.Log($"{Tag} Assemblies: Assembly-CSharp={(gameAsm != null ? "found" : "MISSING")}, Retooled.FSR={(fsrAsm != null ? "found" : "MISSING")}");

                if (fsrAsm != null)
                    fsrContextType = fsrAsm.GetType("Retooled.FSR.FsrContext");

                if (gameAsm != null)
                {
                    gameSettingsType = gameAsm.GetType("GameSettings");
                    InspectAndPatch(gameAsm);
                }

                TriggerFsrVersionQuery();
            }
            catch (Exception ex)
            {
                Debug.LogError($"{Tag} Awake failed: {ex}");
            }
        }

        private void Update()
        {
            frameCount++;

            if (!versionsLogged && fsrContextType != null)
            {
                try
                {
                    PropertyInfo offeredProp = fsrContextType.GetProperty("OfferedVersions", BindingFlags.Public | BindingFlags.Static);
                    object offeredObj = offeredProp?.GetValue(null);
                    if (offeredObj != null)
                    {
                        var list = new List<string>();
                        if (offeredObj is IEnumerable enumerable)
                        {
                            foreach (object item in enumerable)
                                list.Add(item?.ToString() ?? "<null>");
                        }

                        object renderer = fsrContextType.GetProperty("Renderer", BindingFlags.Public | BindingFlags.Static)?.GetValue(null);
                        object defVer = fsrContextType.GetProperty("DefaultVersion", BindingFlags.Public | BindingFlags.Static)?.GetValue(null);
                        Debug.Log($"{Tag} FsrContext.Renderer={renderer}, DefaultVersion={defVer ?? "<null>"}, OfferedVersions=[{string.Join(", ", list)}]");
                        versionsLogged = true;

                        if (!modeForced)
                            ForceAntiAliasingMode();
                    }
                    else if (frameCount == 180)
                    {
                        object renderer = fsrContextType.GetProperty("Renderer", BindingFlags.Public | BindingFlags.Static)?.GetValue(null);
                        Debug.LogWarning($"{Tag} FsrContext.OfferedVersions still null after 180 frames (Renderer={renderer}).");
                        versionsLogged = true;
                        if (!modeForced)
                            ForceAntiAliasingMode();
                    }
                }
                catch (Exception ex)
                {
                    Debug.LogError($"{Tag} Version poll failed: {ex}");
                    versionsLogged = true;
                }
            }
            else if (versionsLogged && !modeForced && frameCount >= 5)
            {
                ForceAntiAliasingMode();
            }
            else if (modeForced && !postCheckLogged && frameCount >= forcedAtFrame + 90)
            {
                postCheckLogged = true;
                LogCurrentGameSettingsMode("90 frames after force");
            }
        }

        private void InspectAndPatch(Assembly gameAsm)
        {
            var harmony = new Harmony("retooled.fsr.linux.enabler");
            Type[] allTypes = SafeGetTypes(gameAsm);

            var relevantTypes = new List<Type>();
            foreach (Type t in allTypes)
            {
                string fn = t.FullName ?? t.Name;
                if (fn.IndexOf("FSR", StringComparison.OrdinalIgnoreCase) >= 0
                    || fn.IndexOf("AntiAliasing", StringComparison.OrdinalIgnoreCase) >= 0
                    || fn.StartsWith("KSP.Retooled.Rendering.AA", StringComparison.OrdinalIgnoreCase))
                {
                    relevantTypes.Add(t);
                }
            }

            Debug.Log($"{Tag} Found {relevantTypes.Count} AA/FSR types in Assembly-CSharp.");

            // 1. Dump enums and discover exact AntiAliasingMode FSR value.
            foreach (Type t in relevantTypes.Where(t => t.IsEnum))
            {
                var entries = new List<string>();
                foreach (object val in Enum.GetValues(t))
                {
                    string name = Enum.GetName(t, val);
                    int intVal = Convert.ToInt32(val);
                    entries.Add($"{name}={intVal}");
                    if (t.Name.IndexOf("AntiAliasingMode", StringComparison.OrdinalIgnoreCase) >= 0)
                    {
                        aaModeEnumType = t;
                        if (name != null && name.IndexOf("FSR", StringComparison.OrdinalIgnoreCase) >= 0)
                            fsrModeValue = intVal;
                    }
                }
                Debug.Log($"{Tag} Enum {t.FullName}: {string.Join(", ", entries)}");
            }

            Debug.Log($"{Tag} Target FSR mode value: {fsrModeValue} (enum={(aaModeEnumType != null ? aaModeEnumType.FullName : "int")})");

            // 2. Inspect and patch methods across relevant types (+ GameSettings AA helpers).
            var typesToScan = new List<Type>(relevantTypes.Where(t => !t.IsEnum && !t.IsInterface));
            if (gameSettingsType != null)
                typesToScan.Add(gameSettingsType);

            int patchedCount = 0;
            var transpilerMethod = new HarmonyMethod(typeof(LinuxFsrEnabler), nameof(OsCheckTranspiler));
            var prefixTrue0 = new HarmonyMethod(typeof(LinuxFsrEnabler), nameof(PrefixReturnTrue));
            var prefixTrueOut = new HarmonyMethod(typeof(LinuxFsrEnabler), nameof(PrefixReturnTrueOutString));
            var prefixNullStr = new HarmonyMethod(typeof(LinuxFsrEnabler), nameof(PrefixReturnNullString));

            const BindingFlags flags = BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Instance | BindingFlags.Static | BindingFlags.DeclaredOnly;

            foreach (Type t in typesToScan)
            {
                string fn = t.FullName ?? t.Name;
                bool isFsrType = fn.IndexOf("FSR", StringComparison.OrdinalIgnoreCase) >= 0;
                bool isGameSettings = t == gameSettingsType;

                if (!isGameSettings)
                    DumpTypeSummary(t, flags);

                foreach (MethodBase mb in GetPatchableMethods(t, flags))
                {
                    if (isGameSettings && mb.Name.IndexOf("AA", StringComparison.OrdinalIgnoreCase) < 0
                        && mb.Name.IndexOf("AntiAliasing", StringComparison.OrdinalIgnoreCase) < 0
                        && mb.Name.IndexOf("FSR", StringComparison.OrdinalIgnoreCase) < 0
                        && mb.Name.IndexOf("Load", StringComparison.OrdinalIgnoreCase) < 0
                        && mb.Name.IndexOf("Apply", StringComparison.OrdinalIgnoreCase) < 0
                        && mb.Name.IndexOf("Save", StringComparison.OrdinalIgnoreCase) < 0
                        && mb.Name.IndexOf("Parse", StringComparison.OrdinalIgnoreCase) < 0)
                    {
                        continue;
                    }

                    List<CodeInstruction> il;
                    try
                    {
                        il = PatchProcessor.GetCurrentInstructions(mb);
                    }
                    catch
                    {
                        continue;
                    }

                    if (il == null || il.Count == 0)
                        continue;

                    bool hasOsCheck = HasOsCheck(il);
                    bool refsFsr = ReferencesToken(il, "FSR") || mb.Name.IndexOf("FSR", StringComparison.OrdinalIgnoreCase) >= 0;
                    bool refsDlssOrXessOnly = !isFsrType && !refsFsr
                        && (mb.Name.IndexOf("DLSS", StringComparison.OrdinalIgnoreCase) >= 0
                            || mb.Name.IndexOf("XeSS", StringComparison.OrdinalIgnoreCase) >= 0
                            || fn.IndexOf("DLSS", StringComparison.OrdinalIgnoreCase) >= 0
                            || fn.IndexOf("XeSS", StringComparison.OrdinalIgnoreCase) >= 0);

                    if (isFsrType && il.Count <= 35)
                        LogIlSummary(t, mb, il);

                    if (hasOsCheck && !refsDlssOrXessOnly && (!isGameSettings || refsFsr))
                    {
                        try
                        {
                            harmony.Patch(mb, transpiler: transpilerMethod);
                            patchedCount++;
                            Debug.Log($"{Tag} Patched OS check via transpiler: {t.FullName}.{mb.Name}");
                        }
                        catch (Exception ex)
                        {
                            Debug.LogError($"{Tag} Transpiler failed on {t.FullName}.{mb.Name}: {ex.Message}");
                        }
                        continue;
                    }

                    // Handle compile-time #if !UNITY_STANDALONE_WIN stubbed methods on FSR types/methods.
                    if ((isFsrType || refsFsr) && mb is MethodInfo mi)
                    {
                        ParameterInfo[] ps = mi.GetParameters();
                        if (mi.ReturnType == typeof(bool) && IsConstantFalseBody(il) && LooksLikeSupportCheck(mi.Name))
                        {
                            try
                            {
                                if (ps.Length == 0)
                                {
                                    harmony.Patch(mi, prefix: prefixTrue0);
                                    patchedCount++;
                                    Debug.Log($"{Tag} Patched constant-false FSR support check (0 args): {t.FullName}.{mi.Name}");
                                }
                                else if (ps.Length == 1 && ps[0].IsOut && ps[0].ParameterType == typeof(string).MakeByRefType())
                                {
                                    harmony.Patch(mi, prefix: prefixTrueOut);
                                    patchedCount++;
                                    Debug.Log($"{Tag} Patched constant-false FSR support check (out string): {t.FullName}.{mi.Name}");
                                }
                            }
                            catch (Exception ex)
                            {
                                Debug.LogError($"{Tag} Prefix failed on {t.FullName}.{mi.Name}: {ex.Message}");
                            }
                        }
                        else if (mi.ReturnType == typeof(string) && ps.Length == 0 && IsWindowsOnlyReasonString(il, out string reasonText))
                        {
                            try
                            {
                                harmony.Patch(mi, prefix: prefixNullStr);
                                patchedCount++;
                                Debug.Log($"{Tag} Patched Windows-only reason string (\"{reasonText}\"): {t.FullName}.{mi.Name}");
                            }
                            catch (Exception ex)
                            {
                                Debug.LogError($"{Tag} Reason prefix failed on {t.FullName}.{mi.Name}: {ex.Message}");
                            }
                        }
                    }
                }
            }

            Debug.Log($"{Tag} Harmony patching complete: {patchedCount} method(s) patched.");
            FrameGenBridge.Install(harmony, gameAsm);
        }

        private void TriggerFsrVersionQuery()
        {
            if (fsrContextType == null)
            {
                Debug.LogWarning($"{Tag} Retooled.FSR.FsrContext type not found.");
                return;
            }

            try
            {
                MethodInfo queryMethod = fsrContextType.GetMethod("QueryVersions", BindingFlags.Public | BindingFlags.Static);
                if (queryMethod == null)
                {
                    Debug.LogWarning($"{Tag} FsrContext.QueryVersions() not found.");
                    return;
                }

                queryMethod.Invoke(null, null);
                Debug.Log($"{Tag} Invoked Retooled.FSR.FsrContext.QueryVersions() on render thread.");
            }
            catch (Exception ex)
            {
                Debug.LogError($"{Tag} FsrContext.QueryVersions() threw: {ex}");
            }
        }

        private void ForceAntiAliasingMode()
        {
            modeForced = true;
            forcedAtFrame = frameCount;

            if (gameSettingsType == null)
            {
                Debug.LogWarning($"{Tag} GameSettings type not found; cannot set ANTI_ALIASING_MODE.");
                return;
            }

            try
            {
                const BindingFlags sFlags = BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Static;
                MemberInfo member = (MemberInfo)gameSettingsType.GetField("ANTI_ALIASING_MODE", sFlags)
                    ?? gameSettingsType.GetProperty("ANTI_ALIASING_MODE", sFlags);

                if (member == null)
                {
                    // Search for any AA mode static field/property.
                    foreach (FieldInfo f in gameSettingsType.GetFields(sFlags))
                    {
                        if (f.Name.IndexOf("ANTI_ALIASING", StringComparison.OrdinalIgnoreCase) >= 0)
                            Debug.Log($"{Tag} GameSettings field: {f.FieldType.Name} {f.Name} = {f.GetValue(null)}");
                    }
                    foreach (PropertyInfo p in gameSettingsType.GetProperties(sFlags))
                    {
                        if (p.Name.IndexOf("ANTI_ALIASING", StringComparison.OrdinalIgnoreCase) >= 0)
                            Debug.Log($"{Tag} GameSettings prop: {p.PropertyType.Name} {p.Name} = {SafeGetProp(p)}");
                    }
                    Debug.LogWarning($"{Tag} GameSettings.ANTI_ALIASING_MODE member not found directly.");
                    return;
                }

                if (member is FieldInfo fi)
                {
                    object oldVal = fi.GetValue(null);
                    object targetVal = ConvertTargetValue(fi.FieldType, fsrModeValue);
                    fi.SetValue(null, targetVal);
                    Debug.Log($"{Tag} Set GameSettings.ANTI_ALIASING_MODE (field): {oldVal} -> {fi.GetValue(null)}");
                }
                else if (member is PropertyInfo pi && pi.CanWrite)
                {
                    object oldVal = SafeGetProp(pi);
                    object targetVal = ConvertTargetValue(pi.PropertyType, fsrModeValue);
                    pi.SetValue(null, targetVal);
                    Debug.Log($"{Tag} Set GameSettings.ANTI_ALIASING_MODE (prop): {oldVal} -> {SafeGetProp(pi)}");
                }

                MethodInfo apply = gameSettingsType.GetMethod("ApplySettings", sFlags, null, Type.EmptyTypes, null);
                if (apply != null)
                {
                    apply.Invoke(null, null);
                    Debug.Log($"{Tag} Called GameSettings.ApplySettings().");
                }

                LogCurrentGameSettingsMode("immediately after force");
            }
            catch (Exception ex)
            {
                Debug.LogError($"{Tag} ForceAntiAliasingMode failed: {ex}");
            }
        }

        private void LogCurrentGameSettingsMode(string context)
        {
            if (gameSettingsType == null)
                return;

            try
            {
                const BindingFlags sFlags = BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Static;
                FieldInfo fi = gameSettingsType.GetField("ANTI_ALIASING_MODE", sFlags);
                if (fi != null)
                {
                    Debug.Log($"{Tag} GameSettings.ANTI_ALIASING_MODE ({context}) = {fi.GetValue(null)}");
                    return;
                }
                PropertyInfo pi = gameSettingsType.GetProperty("ANTI_ALIASING_MODE", sFlags);
                if (pi != null)
                    Debug.Log($"{Tag} GameSettings.ANTI_ALIASING_MODE ({context}) = {SafeGetProp(pi)}");
            }
            catch (Exception ex)
            {
                Debug.LogWarning($"{Tag} Could not read ANTI_ALIASING_MODE ({context}): {ex.Message}");
            }
        }

        private static IEnumerable<CodeInstruction> OsCheckTranspiler(IEnumerable<CodeInstruction> instructions)
        {
            foreach (CodeInstruction instr in instructions)
            {
                if (instr.opcode == OpCodes.Call || instr.opcode == OpCodes.Callvirt)
                {
                    if (instr.operand is MethodInfo mi)
                    {
                        if (mi == AppGetPlatform || (mi.DeclaringType?.FullName == "UnityEngine.Application" && mi.Name == "get_platform"))
                        {
                            // RuntimePlatform.WindowsPlayer == 2
                            var replacement = new CodeInstruction(OpCodes.Ldc_I4, (int)RuntimePlatform.WindowsPlayer);
                            replacement.labels.AddRange(instr.labels);
                            replacement.blocks.AddRange(instr.blocks);
                            yield return replacement;
                            continue;
                        }
                        if (mi == SysInfoGetOsFamily || (mi.DeclaringType?.FullName == "UnityEngine.SystemInfo" && mi.Name == "get_operatingSystemFamily"))
                        {
                            // OperatingSystemFamily.Windows == 2
                            var replacement = new CodeInstruction(OpCodes.Ldc_I4, (int)OperatingSystemFamily.Windows);
                            replacement.labels.AddRange(instr.labels);
                            replacement.blocks.AddRange(instr.blocks);
                            yield return replacement;
                            continue;
                        }
                        if (mi == RuntimeInfoIsOsPlatform || (mi.DeclaringType?.FullName == "System.Runtime.InteropServices.RuntimeInformation" && mi.Name == "IsOSPlatform"))
                        {
                            var replacement = new CodeInstruction(OpCodes.Call, FakeIsOsPlatformMethod);
                            replacement.labels.AddRange(instr.labels);
                            replacement.blocks.AddRange(instr.blocks);
                            yield return replacement;
                            continue;
                        }
                        if (mi == OsGetPlatform || (mi.DeclaringType?.FullName == "System.OperatingSystem" && mi.Name == "get_Platform"))
                        {
                            var replacement = new CodeInstruction(OpCodes.Call, FakeEnvOsPlatformMethod);
                            replacement.labels.AddRange(instr.labels);
                            replacement.blocks.AddRange(instr.blocks);
                            yield return replacement;
                            continue;
                        }
                    }
                }
                yield return instr;
            }
        }

        private static bool FakeIsWindowsPlatform(OSPlatform platform)
        {
            return platform == OSPlatform.Windows;
        }

        private static PlatformID FakeEnvPlatformId(OperatingSystem _)
        {
            return PlatformID.Win32NT;
        }

        private static bool PrefixReturnTrue(ref bool __result)
        {
            __result = true;
            return false;
        }

        private static bool PrefixReturnTrueOutString(ref bool __result, ref string __0)
        {
            __0 = null;
            __result = true;
            return false;
        }

        private static bool PrefixReturnNullString(ref string __result)
        {
            __result = null;
            return false;
        }

        private static bool HasOsCheck(List<CodeInstruction> il)
        {
            foreach (CodeInstruction instr in il)
            {
                if ((instr.opcode == OpCodes.Call || instr.opcode == OpCodes.Callvirt) && instr.operand is MethodInfo mi)
                {
                    string decl = mi.DeclaringType?.FullName ?? string.Empty;
                    if ((decl == "UnityEngine.Application" && mi.Name == "get_platform")
                        || (decl == "UnityEngine.SystemInfo" && mi.Name == "get_operatingSystemFamily")
                        || (decl == "System.Runtime.InteropServices.RuntimeInformation" && mi.Name == "IsOSPlatform")
                        || (decl == "System.OperatingSystem" && mi.Name == "get_Platform"))
                    {
                        return true;
                    }
                }
            }
            return false;
        }

        private static bool ReferencesToken(List<CodeInstruction> il, string token)
        {
            foreach (CodeInstruction instr in il)
            {
                if (instr.operand == null)
                    continue;
                string op = instr.operand.ToString();
                if (op.IndexOf(token, StringComparison.OrdinalIgnoreCase) >= 0)
                    return true;
            }
            return false;
        }

        private static bool IsConstantFalseBody(List<CodeInstruction> il)
        {
            if (il.Count > 8)
                return false;

            bool sawZero = false;
            foreach (CodeInstruction instr in il)
            {
                if (instr.opcode == OpCodes.Call || instr.opcode == OpCodes.Callvirt || instr.opcode == OpCodes.Newobj)
                    return false;
                if (instr.opcode == OpCodes.Ldc_I4_0 || (instr.opcode == OpCodes.Ldc_I4_S && Convert.ToInt32(instr.operand) == 0)
                    || (instr.opcode == OpCodes.Ldc_I4 && Convert.ToInt32(instr.operand) == 0))
                    sawZero = true;
                if (instr.opcode == OpCodes.Ldc_I4_1)
                    return false;
            }
            return sawZero && il[il.Count - 1].opcode == OpCodes.Ret;
        }

        private static bool IsWindowsOnlyReasonString(List<CodeInstruction> il, out string text)
        {
            text = null;
            if (il.Count > 6)
                return false;
            foreach (CodeInstruction instr in il)
            {
                if (instr.opcode == OpCodes.Call || instr.opcode == OpCodes.Callvirt)
                    return false;
                if (instr.opcode == OpCodes.Ldstr && instr.operand is string s)
                {
                    if (s.IndexOf("Windows", StringComparison.OrdinalIgnoreCase) >= 0
                        || s.IndexOf("Linux", StringComparison.OrdinalIgnoreCase) >= 0)
                    {
                        text = s;
                    }
                }
            }
            return text != null && il[il.Count - 1].opcode == OpCodes.Ret;
        }

        private static bool LooksLikeSupportCheck(string name)
        {
            return name.IndexOf("Support", StringComparison.OrdinalIgnoreCase) >= 0
                || name.IndexOf("Avail", StringComparison.OrdinalIgnoreCase) >= 0
                || name.IndexOf("Enable", StringComparison.OrdinalIgnoreCase) >= 0
                || name.IndexOf("Allow", StringComparison.OrdinalIgnoreCase) >= 0
                || name.IndexOf("Platform", StringComparison.OrdinalIgnoreCase) >= 0
                || name.IndexOf("Can", StringComparison.OrdinalIgnoreCase) >= 0
                || name.IndexOf("Check", StringComparison.OrdinalIgnoreCase) >= 0
                || name.IndexOf("Valid", StringComparison.OrdinalIgnoreCase) >= 0;
        }

        private static IEnumerable<MethodBase> GetPatchableMethods(Type t, BindingFlags flags)
        {
            foreach (MethodInfo m in t.GetMethods(flags))
            {
                if (!m.IsAbstract && !m.ContainsGenericParameters && m.GetMethodBody() != null)
                    yield return m;
            }
            foreach (ConstructorInfo c in t.GetConstructors(flags))
            {
                if (!c.IsStatic && !c.ContainsGenericParameters && c.GetMethodBody() != null)
                    yield return c;
            }
        }

        private static void DumpTypeSummary(Type t, BindingFlags flags)
        {
            var sb = new StringBuilder();
            sb.Append($"{Tag} Type {t.FullName}");
            if (t.BaseType != null && t.BaseType != typeof(object))
                sb.Append($" : {t.BaseType.FullName}");

            var staticFields = new List<string>();
            foreach (FieldInfo f in t.GetFields(BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Static | BindingFlags.DeclaredOnly))
            {
                object val = "<err>";
                try { val = f.GetValue(null) ?? "null"; } catch { }
                staticFields.Add($"{f.Name}={val}");
            }
            if (staticFields.Count > 0)
                sb.Append($" | staticFields=[{string.Join(", ", staticFields)}]");

            var methods = t.GetMethods(flags).Select(m => $"{m.ReturnType.Name} {m.Name}({string.Join(",", m.GetParameters().Select(p => p.ParameterType.Name))})").ToArray();
            if (methods.Length > 0)
                sb.Append($" | methods=[{string.Join("; ", methods)}]");

            Debug.Log(sb.ToString());
        }

        private static void LogIlSummary(Type t, MethodBase mb, List<CodeInstruction> il)
        {
            var parts = new List<string>(il.Count);
            foreach (CodeInstruction i in il)
            {
                if (i.operand != null)
                    parts.Add($"{i.opcode} {i.operand}");
                else
                    parts.Add(i.opcode.ToString());
            }
            Debug.Log($"{Tag} IL {t.FullName}.{mb.Name}: {string.Join(" | ", parts)}");
        }

        private static string ReadGraphicsDeviceType()
        {
            try
            {
                PropertyInfo prop = typeof(SystemInfo).GetProperty("graphicsDeviceType", BindingFlags.Public | BindingFlags.Static);
                return prop?.GetValue(null)?.ToString() ?? "Unknown";
            }
            catch
            {
                return "Unknown";
            }
        }

        private static Assembly FindAssembly(string shortName)
        {
            foreach (Assembly a in AppDomain.CurrentDomain.GetAssemblies())
            {
                if (string.Equals(a.GetName().Name, shortName, StringComparison.OrdinalIgnoreCase))
                    return a;
            }
            return null;
        }

        private static Type[] SafeGetTypes(Assembly asm)
        {
            try
            {
                return asm.GetTypes();
            }
            catch (ReflectionTypeLoadException ex)
            {
                return ex.Types.Where(t => t != null).ToArray();
            }
        }

        private static object SafeGetProp(PropertyInfo p)
        {
            try { return p.GetValue(null); } catch { return "<err>"; }
        }

        private static object ConvertTargetValue(Type targetType, int value)
        {
            if (targetType.IsEnum)
                return Enum.ToObject(targetType, value);
            return Convert.ChangeType(value, targetType);
        }
    }
}
