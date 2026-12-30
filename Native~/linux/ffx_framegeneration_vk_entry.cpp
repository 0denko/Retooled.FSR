// Provider registry for the MIT-licensed Linux Vulkan FSR 3.1.6 Frame Generation + Swapchain
// shared library (amd_fidelityfx_framegeneration_vk.so).

#include "api/internal/ffx_provider.h"
#include "framegeneration/fsr3/include/ffx_provider_fsr3framegeneration.h"
#include "framegeneration/fsr3/include/ffx_provider_fsr3framegenerationswapchain.h"

namespace
{
    std::span<ffxProvider* const> FrameGenProviders()
    {
        static ffxProvider_Fsr3FrameGeneration fgProvider;
        static ffxProvider_Fsr3FrameGenerationSwapChain swapchainProvider;
        static ffxProvider* const providers[] = {
            &fgProvider,
            &swapchainProvider,
        };
        return providers;
    }
}

ffxProvider* GetProvider(
    ffxStructType_t descType, uint64_t overrideId, void* device, std::optional<ffxProviderExternal>& extProviderSlot)
{
    return GetProvider(descType, overrideId, device, extProviderSlot, FrameGenProviders());
}

uint64_t GetProviderVersions(ffxStructType_t descType, void* device, uint64_t capacity, uint64_t* versionIds,
    const char** versionNames, std::optional<ffxProviderExternal>& extProviderSlot)
{
    return GetProviderVersions(
        descType, device, capacity, versionIds, versionNames, extProviderSlot, FrameGenProviders());
}
