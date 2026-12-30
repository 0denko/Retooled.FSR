#!/usr/bin/env python3
"""Stages a Linux-buildable view of AMD FidelityFX SDK 2.4.0 MIT sources in the build directory.

Symlinks untouched directories from the upstream Kits/FidelityFX tree and writes minimal,
Linux-specific patched copies for the three upstream MSVC/libstdc++ issues:
  1. api/internal/ffx_provider.h: provides a no-op ffxProviderExternal subclass (Linux has no
     Windows Adrenalin driver-override hook).
  2. upscalers/fsr3/internal/ffx_fsr3upscaler.cpp: fixes lanczos2() calling unqualified abs(float)
     under libstdc++ (upstream FidelityFX-SDK#205).
  3. upscalers/fsr3/internal/ffx_provider_fsr3upscale.cpp: replaces MSVC ui64 literal suffix with ULL.
"""

from __future__ import annotations

import argparse
from pathlib import Path
import shutil
import sys


EXTERNAL_PROVIDER_STUB = """
class ffxProviderExternal : public ffxProvider
{
public:
    ffxProviderExternal(void*, ffxStructType_t) noexcept : ffxProvider(0, 0, "") {}
    bool Valid() const noexcept { return false; }
    bool CanProvide(uint64_t) const override { return false; }
    bool IsSupported(void*) const override { return false; }
    ffxReturnCode_t CreateContext(ffxContext*, ffxCreateContextDescHeader*, Allocator&) override { return FFX_API_RETURN_NO_PROVIDER; }
    ffxReturnCode_t DestroyContext(ffxContext*, Allocator&) override { return FFX_API_RETURN_NO_PROVIDER; }
    ffxReturnCode_t Configure(ffxContext*, const ffxConfigureDescHeader*) const override { return FFX_API_RETURN_NO_PROVIDER; }
    ffxReturnCode_t Query(ffxContext*, ffxQueryDescHeader*) const override { return FFX_API_RETURN_NO_PROVIDER; }
    ffxReturnCode_t Dispatch(ffxContext*, const ffxDispatchDescHeader*) const override { return FFX_API_RETURN_NO_PROVIDER; }
};
"""


def stage_tree(src_root: Path, dst_root: Path) -> None:
    dst_root.mkdir(parents=True, exist_ok=True)
    subdirs = (
        "api",
        "backend/vk",
        "upscalers/include",
        "upscalers/fsr3",
        "framegeneration/include",
        "framegeneration/internal",
        "framegeneration/fsr3/include",
        "framegeneration/fsr3/internal",
        "framegeneration/fsr3/vk",
    )
    for rel in subdirs:
        src_dir = src_root / rel
        if not src_dir.is_dir():
            continue
        for path in src_dir.rglob("*"):
            dst_path = dst_root / path.relative_to(src_root)
            if path.is_dir():
                dst_path.mkdir(parents=True, exist_ok=True)
            else:
                dst_path.parent.mkdir(parents=True, exist_ok=True)
                if not dst_path.exists() or dst_path.read_bytes() != path.read_bytes():
                    shutil.copy2(path, dst_path)


def write_if_changed(dst: Path, content: str) -> None:
    encoded = content.encode("utf-8")
    if dst.exists() and dst.read_bytes() == encoded:
        return
    dst.write_bytes(encoded)


def patch_provider_header(src: Path, dst: Path) -> None:
    text = src.read_text(encoding="utf-8")
    anchor = "struct InternalContextHeader"
    if anchor not in text:
        raise RuntimeError(f"Expected anchor {anchor!r} in {src}")
    write_if_changed(dst, text.replace(anchor, EXTERNAL_PROVIDER_STUB + "\n" + anchor, 1))


def patch_fsr3_upscaler(src: Path, dst: Path) -> None:
    text = src.read_text(encoding="utf-8")
    old = "return abs(value) < FFX_EPSILON ?"
    new = "return fabsf(value) < FFX_EPSILON ?"
    if old not in text:
        raise RuntimeError(f"Expected lanczos2 abs(value) in {src}")
    write_if_changed(dst, text.replace(old, new, 1))


def patch_ui64_literals(src: Path, dst: Path) -> None:
    if not src.is_file():
        return
    text = src.read_text(encoding="utf-8")
    write_if_changed(dst, text.replace("ui64", "ULL"))


def patch_fg_vk_sources(src_dir: Path, dst_dir: Path) -> None:
    if not src_dir.is_dir():
        return
    for src in src_dir.glob("*"):
        if src.suffix not in (".h", ".hpp", ".cpp"):
            continue
        dst = dst_dir / src.name
        text = src.read_text(encoding="utf-8")
        # Guard Windows-only headers.
        text = text.replace("#include <Windows.h>", "#ifdef _WIN32\n#include <Windows.h>\n#endif")
        text = text.replace("#include <windows.h>", "#ifdef _WIN32\n#include <windows.h>\n#endif")
        text = text.replace("#include <synchapi.h>", "#ifdef _WIN32\n#include <synchapi.h>\n#endif")
        # Normalize MSVC backslash include paths (e.g. "..\..\..\backend\vk\ffx_vk.h").
        lines = []
        for line in text.splitlines(keepends=True):
            if line.lstrip().startswith("#include") and "\\" in line:
                line = line.replace("\\", "/")
            lines.append(line)
        text = "".join(lines)
        # Guard Win32-only VK_EXT_full_screen_exclusive fields and switch cases.
        old_fields = (
            "    VkSurfaceFullScreenExclusiveInfoEXT      surfaceFullScreenExclusive;\n"
            "    VkSurfaceFullScreenExclusiveWin32InfoEXT surfaceFullScreenExclusiveWin32;"
        )
        if old_fields in text:
            text = text.replace(old_fields, "#ifdef VK_USE_PLATFORM_WIN32_KHR\n" + old_fields + "\n#endif", 1)
        old_cases = (
            "        case VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_INFO_EXT:\n"
            "            realSwapchainCreateInfo.surfaceFullScreenExclusive       = *reinterpret_cast<const VkSurfaceFullScreenExclusiveInfoEXT*>(pCurrent);\n"
            "            realSwapchainCreateInfo.surfaceFullScreenExclusive.pNext = const_cast<void*>(realSwapchainCreateInfo.swapchain.pNext);  // because pNext is void* instead of const void* in vulkan header\n"
            "            realSwapchainCreateInfo.swapchain.pNext                  = &realSwapchainCreateInfo.surfaceFullScreenExclusive;\n"
            "            break;\n"
            "        case VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_WIN32_INFO_EXT:\n"
            "            FFX_USE_PNEXT_AS_IS(surfaceFullScreenExclusiveWin32, VkSurfaceFullScreenExclusiveWin32InfoEXT);\n"
            "            break;"
        )
        if old_cases in text:
            text = text.replace(old_cases, "#ifdef VK_USE_PLATFORM_WIN32_KHR\n" + old_cases + "\n#endif", 1)
        # Standard C++ requires reinterpret_cast when converting void* to a function pointer.
        text = text.replace(
            "setWaitCallback(static_cast<FfxWaitCallbackFunc>(ptr))",
            "setWaitCallback(reinterpret_cast<FfxWaitCallbackFunc>(ptr))",
        )
        # Loop vkAcquireNextImageKHR with a 100 ms slice while !shutdown so normal UI hitches never
        # trigger spurious VK_TIMEOUT, while window teardown on exit still wakes within 100 ms.
        old_acquire = "VkResult res = vkAcquireNextImageKHR(device, realSwapchain, UINT64_MAX, acquireSemaphore, VK_NULL_HANDLE, &imageIndex);"
        if old_acquire in text:
            text = text.replace(
                old_acquire,
                "VkResult res = VK_TIMEOUT;\n"
                "    while (!shutdown)\n"
                "    {\n"
                "        res = vkAcquireNextImageKHR(device, realSwapchain, 100000000ULL, acquireSemaphore, VK_NULL_HANDLE, &imageIndex);\n"
                "        if (res != VK_TIMEOUT)\n"
                "            break;\n"
                "    }",
                1,
            )
        # Upstream AMD bug in copyAndPresent_presenterThread (eComposeOnGameQueue path):
        # frameRenderedSemaphores[imageIndex] was added to toSignal unconditionally before checking
        # res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR, poisoning binary semaphores on failed acquire.
        old_bin_sem = (
            "                            toWait.add(presenter->compositionSemaphore, frameInfo.presentIndex);  // composition to finish\n"
            "                            toSignal.add(presenter->frameRenderedSemaphores[imageIndex]);  // frame ready for present. Not a timeline semaphore"
        )
        if old_bin_sem in text:
            text = text.replace(
                old_bin_sem,
                "                            toWait.add(presenter->compositionSemaphore, frameInfo.presentIndex);  // composition to finish",
                1,
            )
        old_copy_ok = (
            "                            if (res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR)\n"
            "                            {\n"
            "                                toWait.add(imageAvailableSemaphore);  // swapchain image to be available"
        )
        if old_copy_ok in text:
            text = text.replace(
                old_copy_ok,
                "                            if (res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR)\n"
                "                            {\n"
                "                                toWait.add(imageAvailableSemaphore);  // swapchain image to be available\n"
                "                                toSignal.add(presenter->frameRenderedSemaphores[imageIndex]);  // frame ready for present. Not a timeline semaphore",
                1,
            )
        # Upstream AMD bug: when pacing entries are dropped, advance replacementBufferSemaphore alongside
        # presentSemaphore so queuePresent() cannot deadlock waiting for a dropped slot's value.
        old_drop_advance = (
            "                    if (presenter->lastPresentSemaphoreValue != entry.numFramesSentForPresentationBase)\n"
            "                    {\n"
            "                        presenter->presentQueue.submit(VK_NULL_HANDLE, presenter->presentSemaphore, entry.numFramesSentForPresentationBase);\n"
            "                        presenter->lastPresentSemaphoreValue = entry.numFramesSentForPresentationBase;\n"
            "                    }"
        )
        if old_drop_advance in text:
            text = text.replace(
                old_drop_advance,
                "                    if (presenter->lastPresentSemaphoreValue != entry.numFramesSentForPresentationBase)\n"
                "                    {\n"
                "                        SubmissionSemaphores dropWait;\n"
                "                        SubmissionSemaphores dropSignal;\n"
                "                        dropSignal.add(presenter->presentSemaphore, entry.numFramesSentForPresentationBase);\n"
                "                        dropSignal.add(presenter->replacementBufferSemaphore, entry.numFramesSentForPresentationBase);\n"
                "                        presenter->presentQueue.submit(VK_NULL_HANDLE, dropWait, dropSignal);\n"
                "                        presenter->lastPresentSemaphoreValue = entry.numFramesSentForPresentationBase;\n"
                "                    }",
            )
        # Never propagate VK_TIMEOUT into lastPresentResult (invalid VkResult for vkQueuePresentKHR).
        text = text.replace(
            "presenter->lastPresentResult.store(res);",
            "if (res != VK_TIMEOUT) presenter->lastPresentResult.store(res);",
        )
        # Prevent cross-queue GPU wait deadlock with Vulkan overlay layers (MangoHud, Steam Overlay)
        # on single-graphics-queue drivers (Mesa RADV, eComposeOnGameQueue): those layers submit HUD
        # draws onto gameQueue from inside vkQueuePresentKHR on presentQueue, which deadlocks if
        # gameQueue has a pending GPU wait on presentSemaphore / replacementBufferSemaphore.
        old_gpu_present_wait = (
            "    else if (presentInfo.compositionMode == FGSwapchainCompositionMode::eComposeOnGameQueue)\n"
            "    {\n"
            "        // when there is a copy on the present queue from the present thread, the interpolation output will be available when the present semaphore is signaled\n"
            "        semaphoresToWait.add(presentInfo.presentSemaphore, interpolationOutputs[interpolationBufferIndex].availabilitySemaphoreValue);\n"
            "    }"
        )
        if old_gpu_present_wait in text:
            text = text.replace(
                old_gpu_present_wait,
                "    else if (presentInfo.compositionMode == FGSwapchainCompositionMode::eComposeOnGameQueue)\n"
                "    {\n"
                "        // Wait on the CPU instead of queueing a GPU wait on presentSemaphore onto gameQueue,\n"
                "        // so overlay layers (MangoHud / Steam Overlay) can draw on gameQueue during vkQueuePresentKHR.\n"
                "        const uint64_t availVal = interpolationOutputs[interpolationBufferIndex].availabilitySemaphoreValue;\n"
                "        if (availVal > 0)\n"
                "        {\n"
                "            waitForSemaphoreValue(presentInfo.device, presentInfo.presentSemaphore, availVal, 2000000000ULL, presentInfo.waitCallback);\n"
                "        }\n"
                "    }",
                1,
            )
        old_acquire_wait = (
            "    toWait.add(presentInfo.replacementBufferSemaphore, replacementSwapBuffers[*pImageIndex].availabilitySemaphoreValue);"
        )
        if old_acquire_wait in text:
            text = text.replace(
                old_acquire_wait,
                "    const uint64_t replAvail = replacementSwapBuffers[*pImageIndex].availabilitySemaphoreValue;\n"
                "    if (replAvail > 0)\n"
                "    {\n"
                "        waitForSemaphoreValue(presentInfo.device, presentInfo.replacementBufferSemaphore, replAvail, 2000000000ULL, presentInfo.waitCallback);\n"
                "    }",
                1,
            )
        old_wait_presents = (
            "    bool waitRes = waitForSemaphoreValue(presentInfo.device, presentInfo.gameSemaphore, gameSemaphoreValue, UINT64_MAX, presentInfo.waitCallback);\n"
            "    waitRes &= waitForSemaphoreValue(presentInfo.device, presentInfo.interpolationSemaphore, interpolationSemaphoreValue, UINT64_MAX, presentInfo.waitCallback);\n"
            "\n"
            "    if (framesSentForPresentation > 0)\n"
            "    {\n"
            "        waitRes &= waitForSemaphoreValue(presentInfo.device, presentInfo.presentSemaphore, framesSentForPresentation, UINT64_MAX, presentInfo.waitCallback);\n"
            "    }"
        )
        if old_wait_presents in text:
            text = text.replace(
                old_wait_presents,
                "    constexpr uint64_t kShutdownWaitNs = 2000000000ULL;\n"
                "    bool waitRes = waitForSemaphoreValue(presentInfo.device, presentInfo.gameSemaphore, gameSemaphoreValue, kShutdownWaitNs, presentInfo.waitCallback);\n"
                "    waitRes &= waitForSemaphoreValue(presentInfo.device, presentInfo.interpolationSemaphore, interpolationSemaphoreValue, kShutdownWaitNs, presentInfo.waitCallback);\n"
                "\n"
                "    if (framesSentForPresentation > 0)\n"
                "    {\n"
                "        waitRes &= waitForSemaphoreValue(presentInfo.device, presentInfo.presentSemaphore, framesSentForPresentation, kShutdownWaitNs, presentInfo.waitCallback);\n"
                "    }",
                1,
            )
        text = text.replace(
            "waitForSemaphoreValue(presenter->device, presenter->presentSemaphore, numFramesSentForPresentation);",
            "waitForSemaphoreValue(presenter->device, presenter->presentSemaphore, numFramesSentForPresentation, 2000000000ULL);",
        )
        # Avoid burning a full CPU core spinning in waitForPerformanceCount during frame pacing.
        old_spin = (
            "    do\n"
            "    {\n"
            "        QueryPerformanceCounter(reinterpret_cast<LARGE_INTEGER*>(&currentCount));\n"
            "    } while (currentCount < targetCount);"
        )
        if old_spin in text:
            text = text.replace(
                old_spin,
                "    QueryPerformanceCounter(reinterpret_cast<LARGE_INTEGER*>(&currentCount));\n"
                "    while (currentCount < targetCount)\n"
                "    {\n"
                "        const int64_t remaining = targetCount - currentCount;\n"
                "        if (remaining > 500000LL)\n"
                "        {\n"
                "            struct timespec ts{};\n"
                "            ts.tv_nsec = static_cast<long>(remaining > 2000000LL ? 1000000LL : remaining / 2);\n"
                "            nanosleep(&ts, nullptr);\n"
                "        }\n"
                "        else\n"
                "        {\n"
                "            std::this_thread::yield();\n"
                "        }\n"
                "        QueryPerformanceCounter(reinterpret_cast<LARGE_INTEGER*>(&currentCount));\n"
                "    }",
                1,
            )
        # Replace MSVC ui64 literal suffix with ULL.
        text = text.replace("ui64", "ULL")
        write_if_changed(dst, text)


def patch_internal_types(src: Path, dst: Path) -> None:
    text = src.read_text(encoding="utf-8")
    old = "#define FFX_SDK_DEFAULT_CONTEXT_SIZE (1024 * 128)"
    new = "#define FFX_SDK_DEFAULT_CONTEXT_SIZE (1024 * 256)"
    if old not in text:
        raise RuntimeError(f"Expected FFX_SDK_DEFAULT_CONTEXT_SIZE in {src}")
    write_if_changed(dst, text.replace(old, new, 1))


def patch_vk_backend(src: Path, dst: Path) -> None:
    """Allow DEVICE_LOCAL|HOST_VISIBLE fallback when no non-host-visible DEVICE_LOCAL heap exists
    (unified-memory iGPUs such as AMD Renoir Vega, ReBAR GPUs, and Mesa Lavapipe)."""
    text = src.read_text(encoding="utf-8")
    old = (
        "    for (uint32_t i = 0; i < memProperties.memoryTypeCount; i++) {\n"
        "        if ((memRequirements.memoryTypeBits & (1 << i)) && (memProperties.memoryTypes[i].propertyFlags & requestedProperties)) {\n"
        "\n"
        "            // if just device-local memory is requested, make sure this is the invisible heap to prevent over-subscribing the local heap\n"
        "            if (requestedProperties == VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT && (memProperties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))\n"
        "                continue;\n"
        "\n"
        "            bestCandidate = i;\n"
        "            outProperties = memProperties.memoryTypes[i].propertyFlags;\n"
        "\n"
        "            // if host-visible memory is requested, check for host coherency as well and if available, return immediately\n"
        "            if ((requestedProperties & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) && (memProperties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))\n"
        "                return bestCandidate;\n"
        "        }\n"
        "    }\n"
        "\n"
        "    return bestCandidate;"
    )
    new = (
        "    uint32_t fallbackCandidate = UINT32_MAX;\n"
        "    VkMemoryPropertyFlags fallbackProps = 0;\n"
        "    for (uint32_t i = 0; i < memProperties.memoryTypeCount; i++) {\n"
        "        if ((memRequirements.memoryTypeBits & (1u << i)) && ((memProperties.memoryTypes[i].propertyFlags & requestedProperties) == requestedProperties)) {\n"
        "\n"
        "            // Prefer non-host-visible device-local heap when available, but keep a host-visible\n"
        "            // fallback for unified-memory iGPUs, ReBAR GPUs, and software Vulkan.\n"
        "            if (requestedProperties == VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT && (memProperties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {\n"
        "                if (fallbackCandidate == UINT32_MAX) {\n"
        "                    fallbackCandidate = i;\n"
        "                    fallbackProps = memProperties.memoryTypes[i].propertyFlags;\n"
        "                }\n"
        "                continue;\n"
        "            }\n"
        "\n"
        "            bestCandidate = i;\n"
        "            outProperties = memProperties.memoryTypes[i].propertyFlags;\n"
        "\n"
        "            // if host-visible memory is requested, check for host coherency as well and if available, return immediately\n"
        "            if ((requestedProperties & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) && (memProperties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))\n"
        "                return bestCandidate;\n"
        "        }\n"
        "    }\n"
        "\n"
        "    if (bestCandidate == UINT32_MAX && fallbackCandidate != UINT32_MAX) {\n"
        "        outProperties = fallbackProps;\n"
        "        return fallbackCandidate;\n"
        "    }\n"
        "\n"
        "    return bestCandidate;"
    )
    if old not in text:
        raise RuntimeError(f"Expected findMemoryTypeIndex loop in {src}")
    write_if_changed(dst, text.replace(old, new, 1))


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--sdk-dir", required=True, type=Path, help="Path to Kits/FidelityFX directory")
    parser.add_argument("--out-dir", required=True, type=Path, help="Output staged SDK directory")
    args = parser.parse_args()

    sdk_dir = args.sdk_dir.resolve()
    out_dir = args.out_dir.resolve()

    stage_tree(sdk_dir, out_dir)

    patch_internal_types(
        sdk_dir / "api/internal/ffx_internal_types.h",
        out_dir / "api/internal/ffx_internal_types.h",
    )
    patch_provider_header(sdk_dir / "api/internal/ffx_provider.h", out_dir / "api/internal/ffx_provider.h")
    patch_vk_backend(sdk_dir / "backend/vk/ffx_vk.cpp", out_dir / "backend/vk/ffx_vk.cpp")
    patch_fsr3_upscaler(
        sdk_dir / "upscalers/fsr3/internal/ffx_fsr3upscaler.cpp",
        out_dir / "upscalers/fsr3/internal/ffx_fsr3upscaler.cpp",
    )
    fi_cpp = sdk_dir / "framegeneration/fsr3/internal/ffx_frameinterpolation.cpp"
    if fi_cpp.is_file():
        patch_fsr3_upscaler(
            fi_cpp,
            out_dir / "framegeneration/fsr3/internal/ffx_frameinterpolation.cpp",
        )
    patch_ui64_literals(
        sdk_dir / "upscalers/fsr3/internal/ffx_provider_fsr3upscale.cpp",
        out_dir / "upscalers/fsr3/internal/ffx_provider_fsr3upscale.cpp",
    )
    patch_ui64_literals(
        sdk_dir / "framegeneration/fsr3/internal/ffx_provider_fsr3framegeneration.cpp",
        out_dir / "framegeneration/fsr3/internal/ffx_provider_fsr3framegeneration.cpp",
    )
    patch_fg_vk_sources(
        sdk_dir / "framegeneration/fsr3/vk",
        out_dir / "framegeneration/fsr3/vk",
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
