using System;
using System.Diagnostics;
using System.Reflection;
using System.Runtime.InteropServices;
using HarmonyLib;
using UnityEngine;
using Debug = UnityEngine.Debug;

namespace LinuxFsrEnabler
{
    /// <summary>
    /// Temporary Harmony bridge feeding KSP Retooled's FSR HUD-less color, depth, motion vectors,
    /// and camera pose into Retooled.FrameGeneration.Native.so on Linux Vulkan.
    /// </summary>
    internal static class FrameGenBridge
    {
        private const string Tag = "[LinuxFsrEnabler:FG]";
        private const string FgLib = "Retooled.FrameGeneration.Native";
        private const int AbiVersion = 4;
        private const int PrepareEvent = 0x52544647;

        [StructLayout(LayoutKind.Sequential)]
        private struct FgVec3
        {
            public float x;
            public float y;
            public float z;
        }

        [StructLayout(LayoutKind.Sequential)]
        private struct FgFrameData
        {
            public ulong id;
            public long qpc;
            public IntPtr color;
            public IntPtr depth;
            public IntPtr motion;
            public int renderWidth;
            public int renderHeight;
            public float jitterX;
            public float jitterY;
            public float nearPlane;
            public float fovY;
            public FgVec3 position;
            public FgVec3 up;
            public FgVec3 right;
            public FgVec3 forward;
            public int reset;
            public int pad;
        }

        [DllImport(FgLib)]
        private static extern int FgGetAbiVersion();

        [DllImport(FgLib)]
        private static extern int FgGetStartupSelection();

        [DllImport(FgLib)]
        private static extern int FgGetAvailability();

        [DllImport(FgLib)]
        private static extern int FgCanCapture();

        [DllImport(FgLib)]
        private static extern IntPtr FgGetPrepareCallback();

        [DllImport(FgLib)]
        private static extern int FgQueueFrame(int version, int size, ref FgFrameData frame);

        [DllImport(FgLib)]
        private static extern void FgTrackRealFrame(ulong id, long qpc);

        private static bool active;
        private static IntPtr prepareCallback;
        private static int lastAvailability = -1;
        private static ulong frameId;
        private static int queuedCount;
        private static int rejectedCount;
        private static int lastRenderW;
        private static int lastRenderH;
        private static int lastOutputW;
        private static int lastOutputH;
        private static int lastCameraInstanceId;

        // Cached reflection members for KSP.Retooled.Rendering.AA.FSR / TemporalInputs / UnityEngine
        private static FieldInfo fsrReadyField;
        private static FieldInfo fsrOutputField;
        private static FieldInfo fsrInputsField;
        private static PropertyInfo tiDepthProp;
        private static PropertyInfo tiMotionProp;
        private static PropertyInfo tiJitterProp;
        private static MethodInfo texGetNativePtr;
        private static PropertyInfo texWidthProp;
        private static PropertyInfo texHeightProp;
        private static MethodInfo cmdIssuePluginEventAndData;

        // Camera reflection (avoids UnityEngine stub mismatches)
        private static PropertyInfo camNearProp;
        private static PropertyInfo camFovProp;
        private static PropertyInfo compTransformProp;
        private static PropertyInfo tfPosProp;
        private static PropertyInfo tfUpProp;
        private static PropertyInfo tfRightProp;
        private static PropertyInfo tfForwardProp;
        private static FieldInfo vec2XField;
        private static FieldInfo vec2YField;
        private static FieldInfo vec3XField;
        private static FieldInfo vec3YField;
        private static FieldInfo vec3ZField;

        // Latest scene camera state captured in FSR.OnCameraPreCull
        private static float camNear = 0.1f;
        private static float camFovY = 1.0471976f;
        private static FgVec3 camPos;
        private static FgVec3 camUp = new FgVec3 { y = 1f };
        private static FgVec3 camRight = new FgVec3 { x = 1f };
        private static FgVec3 camForward = new FgVec3 { z = 1f };
        private static bool hasCamera;

        internal static void Install(Harmony harmony, Assembly gameAsm)
        {
            try
            {
                int abi = FgGetAbiVersion();
                int sel = FgGetStartupSelection();
                int avail = FgGetAvailability();
                prepareCallback = FgGetPrepareCallback();
                lastAvailability = avail;

                int structSize = Marshal.SizeOf(typeof(FgFrameData));
                Debug.Log($"{Tag} Native plugin detected: ABI={abi} (expected {AbiVersion}), structSize={structSize}, startupSelection={sel}, availability={avail}, canCapture={FgCanCapture()}, prepareCb=0x{prepareCallback.ToInt64():X}");

                if (abi != AbiVersion || structSize != 120)
                {
                    Debug.LogWarning($"{Tag} ABI/struct mismatch (abi={abi}, size={structSize}); skipping FG bridge.");
                    return;
                }

                if (prepareCallback == IntPtr.Zero)
                {
                    Debug.Log($"{Tag} Frame generation mode is not 'on' (prepareCb=0); bridge inactive.");
                    return;
                }

                Type fsrType = gameAsm.GetType("KSP.Retooled.Rendering.AA.FSR");
                Type tiType = gameAsm.GetType("KSP.Retooled.Rendering.AA.TemporalInputs");
                if (fsrType == null || tiType == null)
                {
                    Debug.LogWarning($"{Tag} Could not find FSR or TemporalInputs types.");
                    return;
                }

                const BindingFlags instFlags = BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Instance;
                fsrReadyField = fsrType.GetField("ready", instFlags);
                fsrOutputField = fsrType.GetField("output", instFlags);
                fsrInputsField = fsrType.GetField("inputs", instFlags);
                tiDepthProp = tiType.GetProperty("Depth", instFlags);
                tiMotionProp = tiType.GetProperty("Motion", instFlags);
                tiJitterProp = tiType.GetProperty("Jitter", instFlags);

                Assembly coreAsm = typeof(Application).Assembly;
                Type texType = coreAsm.GetType("UnityEngine.Texture");
                Type cmdType = coreAsm.GetType("UnityEngine.Rendering.CommandBuffer");
                Type camType = coreAsm.GetType("UnityEngine.Camera");
                Type compType = coreAsm.GetType("UnityEngine.Component");
                Type tfType = coreAsm.GetType("UnityEngine.Transform");
                Type vec2Type = coreAsm.GetType("UnityEngine.Vector2");
                Type vec3Type = coreAsm.GetType("UnityEngine.Vector3");

                texGetNativePtr = texType?.GetMethod("GetNativeTexturePtr", BindingFlags.Public | BindingFlags.Instance, null, Type.EmptyTypes, null);
                texWidthProp = texType?.GetProperty("width", BindingFlags.Public | BindingFlags.Instance);
                texHeightProp = texType?.GetProperty("height", BindingFlags.Public | BindingFlags.Instance);
                cmdIssuePluginEventAndData = cmdType?.GetMethod(
                    "IssuePluginEventAndData",
                    BindingFlags.Public | BindingFlags.Instance,
                    null,
                    new[] { typeof(IntPtr), typeof(int), typeof(IntPtr) },
                    null);

                camNearProp = camType?.GetProperty("nearClipPlane", BindingFlags.Public | BindingFlags.Instance);
                camFovProp = camType?.GetProperty("fieldOfView", BindingFlags.Public | BindingFlags.Instance);
                compTransformProp = compType?.GetProperty("transform", BindingFlags.Public | BindingFlags.Instance);
                tfPosProp = tfType?.GetProperty("position", BindingFlags.Public | BindingFlags.Instance);
                tfUpProp = tfType?.GetProperty("up", BindingFlags.Public | BindingFlags.Instance);
                tfRightProp = tfType?.GetProperty("right", BindingFlags.Public | BindingFlags.Instance);
                tfForwardProp = tfType?.GetProperty("forward", BindingFlags.Public | BindingFlags.Instance);
                vec2XField = vec2Type?.GetField("x", BindingFlags.Public | BindingFlags.Instance);
                vec2YField = vec2Type?.GetField("y", BindingFlags.Public | BindingFlags.Instance);
                vec3XField = vec3Type?.GetField("x", BindingFlags.Public | BindingFlags.Instance);
                vec3YField = vec3Type?.GetField("y", BindingFlags.Public | BindingFlags.Instance);
                vec3ZField = vec3Type?.GetField("z", BindingFlags.Public | BindingFlags.Instance);

                if (fsrReadyField == null || fsrOutputField == null || fsrInputsField == null
                    || tiDepthProp == null || tiMotionProp == null || texGetNativePtr == null
                    || cmdIssuePluginEventAndData == null)
                {
                    Debug.LogWarning($"{Tag} Missing reflection handles for FSR/CommandBuffer; skipping FG bridge.");
                    return;
                }

                MethodInfo preCull = fsrType.GetMethod("OnCameraPreCull", instFlags);
                MethodInfo recordAA = fsrType.GetMethod("RecordAA", instFlags);
                if (preCull != null)
                {
                    harmony.Patch(preCull, postfix: new HarmonyMethod(typeof(FrameGenBridge), nameof(OnCameraPreCullPostfix)));
                }
                if (recordAA != null)
                {
                    harmony.Patch(recordAA, postfix: new HarmonyMethod(typeof(FrameGenBridge), nameof(RecordAAPostfix)));
                    active = true;
                    Debug.Log($"{Tag} Hooked FSR.OnCameraPreCull + FSR.RecordAA for live Linux Frame Generation!");
                }
            }
            catch (DllNotFoundException)
            {
                Debug.Log($"{Tag} Retooled.FrameGeneration.Native.so not loaded; FG bridge disabled.");
            }
            catch (EntryPointNotFoundException ex)
            {
                Debug.LogWarning($"{Tag} Missing FG entry point: {ex.Message}");
            }
            catch (Exception ex)
            {
                Debug.LogError($"{Tag} Install failed: {ex}");
            }
        }

        private static FgVec3 ReadVec3(object v)
        {
            if (v == null || vec3XField == null || vec3YField == null || vec3ZField == null)
                return default;
            return new FgVec3
            {
                x = Convert.ToSingle(vec3XField.GetValue(v)),
                y = Convert.ToSingle(vec3YField.GetValue(v)),
                z = Convert.ToSingle(vec3ZField.GetValue(v)),
            };
        }

        private static void OnCameraPreCullPostfix(object __0)
        {
            if (!active || __0 == null)
                return;

            try
            {
                if (camNearProp != null)
                {
                    float near = Convert.ToSingle(camNearProp.GetValue(__0));
                    if (near > 0f && !float.IsNaN(near) && !float.IsInfinity(near))
                        camNear = near;
                }
                if (camFovProp != null)
                {
                    float fovRad = Convert.ToSingle(camFovProp.GetValue(__0)) * (float)(Math.PI / 180.0);
                    if (fovRad > 0.01f && fovRad < 3.13f)
                        camFovY = fovRad;
                }
                object tf = compTransformProp?.GetValue(__0);
                if (tf != null)
                {
                    camPos = ReadVec3(tfPosProp?.GetValue(tf));
                    camUp = ReadVec3(tfUpProp?.GetValue(tf));
                    camRight = ReadVec3(tfRightProp?.GetValue(tf));
                    camForward = ReadVec3(tfForwardProp?.GetValue(tf));
                }
                lastCameraInstanceId = __0.GetHashCode();
                hasCamera = true;
            }
            catch
            {
                // Ignore transient camera errors.
            }
        }

        private static void RecordAAPostfix(object __instance, object __0)
        {
            if (!active || __instance == null || __0 == null || prepareCallback == IntPtr.Zero)
                return;

            try
            {
                int avail = FgGetAvailability();
                if (avail != lastAvailability)
                {
                    Debug.Log($"{Tag} Availability changed: {lastAvailability} -> {avail} (canCapture={FgCanCapture()})");
                    lastAvailability = avail;
                }

                if (FgCanCapture() == 0)
                    return;

                bool ready = (bool)fsrReadyField.GetValue(__instance);
                if (!ready)
                    return;

                object outputTex = fsrOutputField.GetValue(__instance);
                object inputsObj = fsrInputsField.GetValue(__instance);
                if (outputTex == null || inputsObj == null)
                    return;

                object depthTex = tiDepthProp.GetValue(inputsObj);
                object motionTex = tiMotionProp.GetValue(inputsObj);
                if (depthTex == null || motionTex == null)
                    return;

                IntPtr colorPtr = (IntPtr)texGetNativePtr.Invoke(outputTex, null);
                IntPtr depthPtr = (IntPtr)texGetNativePtr.Invoke(depthTex, null);
                IntPtr motionPtr = (IntPtr)texGetNativePtr.Invoke(motionTex, null);
                int outW = Convert.ToInt32(texWidthProp.GetValue(outputTex));
                int outH = Convert.ToInt32(texHeightProp.GetValue(outputTex));
                int renderW = Convert.ToInt32(texWidthProp.GetValue(depthTex));
                int renderH = Convert.ToInt32(texHeightProp.GetValue(depthTex));

                if (colorPtr == IntPtr.Zero || depthPtr == IntPtr.Zero || motionPtr == IntPtr.Zero
                    || renderW <= 0 || renderH <= 0 || outW <= 0 || outH <= 0)
                    return;

                float jx = 0f, jy = 0f;
                if (tiJitterProp != null)
                {
                    object j = tiJitterProp.GetValue(inputsObj);
                    if (j != null && vec2XField != null && vec2YField != null)
                    {
                        jx = Convert.ToSingle(vec2XField.GetValue(j));
                        jy = Convert.ToSingle(vec2YField.GetValue(j));
                    }
                }

                bool reset = queuedCount == 0
                    || renderW != lastRenderW || renderH != lastRenderH
                    || outW != lastOutputW || outH != lastOutputH;
                lastRenderW = renderW;
                lastRenderH = renderH;
                lastOutputW = outW;
                lastOutputH = outH;

                ulong id = ++frameId;
                long qpc = (long)(Stopwatch.GetTimestamp() * (1_000_000_000.0 / Stopwatch.Frequency));
                if (qpc <= 0)
                    qpc = (long)id * 16_666_667L;

                var data = new FgFrameData
                {
                    id = id,
                    qpc = qpc,
                    color = colorPtr,
                    depth = depthPtr,
                    motion = motionPtr,
                    renderWidth = renderW,
                    renderHeight = renderH,
                    jitterX = jx,
                    jitterY = jy,
                    nearPlane = hasCamera ? camNear : 0.1f,
                    fovY = hasCamera ? camFovY : 1.0471976f,
                    position = camPos,
                    up = camUp,
                    right = camRight,
                    forward = camForward,
                    reset = reset ? 1 : 0,
                };

                FgTrackRealFrame(id, qpc);
                int ok = FgQueueFrame(AbiVersion, 120, ref data);
                if (ok != 0)
                {
                    cmdIssuePluginEventAndData.Invoke(__0, new object[] { prepareCallback, PrepareEvent, new IntPtr((long)id) });
                    queuedCount++;
                    if (queuedCount == 1 || queuedCount % 600 == 0)
                    {
                        Debug.Log($"{Tag} Queued FG frame #{queuedCount} (id={id}, render={renderW}x{renderH}, out={outW}x{outH}, cam={lastCameraInstanceId}, avail={avail})");
                    }
                }
                else
                {
                    rejectedCount++;
                    if (rejectedCount <= 5)
                    {
                        Debug.LogWarning($"{Tag} FgQueueFrame rejected frame id={id} (render={renderW}x{renderH}, out={outW}x{outH}, near={data.nearPlane}, fovY={data.fovY}, canCapture={FgCanCapture()})");
                    }
                }
            }
            catch (Exception ex)
            {
                Debug.LogError($"{Tag} RecordAAPostfix failed: {ex}");
                active = false;
            }
        }
    }
}
