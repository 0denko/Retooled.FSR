// Headless Linux Vulkan test harness for Retooled.FrameGeneration.Native.so and
// amd_fidelityfx_framegeneration_vk.so (MIT FSR 3.1.6 Frame Generation + Vulkan swapchain provider).

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <string>
#include <vector>

#if !defined(_WIN32)
#define __declspec(x)
#endif
#include "framegeneration/include/ffx_framegeneration.h"
#include "framegeneration/include/vk/ffx_api_framegeneration_vk.h"
#if !defined(_WIN32)
#undef __declspec
#endif

namespace
{
    constexpr uint32_t Width = 640;
    constexpr uint32_t Height = 360;

    bool CheckVk(const char* what, VkResult r)
    {
        if (r == VK_SUCCESS)
            return true;
        std::printf("%s failed: VkResult %d\n", what, static_cast<int>(r));
        return false;
    }

    std::filesystem::path ExeDir()
    {
        std::error_code ec;
        return std::filesystem::read_symlink("/proc/self/exe", ec).parent_path();
    }

    bool CheckPluginAbi()
    {
        std::printf("\n--- Retooled.FrameGeneration.Native.so ABI check ---\n");
        const auto pluginPath = ExeDir() / "Retooled.FrameGeneration.Native.so";
        dlerror();
        void* mod = dlopen(pluginPath.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!mod)
        {
            std::printf("dlopen %s failed: %s\n", pluginPath.c_str(), dlerror());
            return false;
        }
        const char* symbols[] = {
            "UnityPluginLoad",
            "UnityPluginUnload",
            "FgGetAbiVersion",
            "FgGetStartupSelection",
            "FgGetAvailability",
            "FgCanCapture",
            "FgGetPrepareCallback",
            "FgQueueFrame",
            "FgTrackRealFrame",
        };
        for (const char* sym : symbols)
        {
            if (!dlsym(mod, sym))
            {
                std::printf("missing symbol in Retooled.FrameGeneration.Native.so: %s\n", sym);
                dlclose(mod);
                return false;
            }
        }
        auto getAbi = reinterpret_cast<int (*)()>(dlsym(mod, "FgGetAbiVersion"));
        const int abi = getAbi();
        std::printf("Retooled.FrameGeneration.Native.so loaded cleanly (ABI %d)\n", abi);
        dlclose(mod);
        return abi == 4;
    }

    struct VkEnv
    {
        void* loader = nullptr;
        PFN_vkGetInstanceProcAddr getInstanceProcAddr = nullptr;
        PFN_vkGetDeviceProcAddr getDeviceProcAddr = nullptr;
        VkInstance instance = VK_NULL_HANDLE;
        VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
        VkDevice device = VK_NULL_HANDLE;
        VkQueue queue = VK_NULL_HANDLE;
        uint32_t queueFamily = 0;
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        VkPhysicalDeviceMemoryProperties memProps{};

        PFN_vkDestroyInstance vkDestroyInstance = nullptr;
        PFN_vkDestroyDevice vkDestroyDevice = nullptr;
        PFN_vkGetDeviceQueue vkGetDeviceQueue = nullptr;
        PFN_vkCreateCommandPool vkCreateCommandPool = nullptr;
        PFN_vkDestroyCommandPool vkDestroyCommandPool = nullptr;
        PFN_vkAllocateCommandBuffers vkAllocateCommandBuffers = nullptr;
        PFN_vkBeginCommandBuffer vkBeginCommandBuffer = nullptr;
        PFN_vkEndCommandBuffer vkEndCommandBuffer = nullptr;
        PFN_vkResetCommandBuffer vkResetCommandBuffer = nullptr;
        PFN_vkCreateFence vkCreateFence = nullptr;
        PFN_vkDestroyFence vkDestroyFence = nullptr;
        PFN_vkResetFences vkResetFences = nullptr;
        PFN_vkWaitForFences vkWaitForFences = nullptr;
        PFN_vkQueueSubmit vkQueueSubmit = nullptr;
        PFN_vkDeviceWaitIdle vkDeviceWaitIdle = nullptr;
        PFN_vkCreateImage vkCreateImage = nullptr;
        PFN_vkDestroyImage vkDestroyImage = nullptr;
        PFN_vkGetImageMemoryRequirements vkGetImageMemoryRequirements = nullptr;
        PFN_vkBindImageMemory vkBindImageMemory = nullptr;
        PFN_vkCreateBuffer vkCreateBuffer = nullptr;
        PFN_vkDestroyBuffer vkDestroyBuffer = nullptr;
        PFN_vkGetBufferMemoryRequirements vkGetBufferMemoryRequirements = nullptr;
        PFN_vkBindBufferMemory vkBindBufferMemory = nullptr;
        PFN_vkAllocateMemory vkAllocateMemory = nullptr;
        PFN_vkFreeMemory vkFreeMemory = nullptr;
        PFN_vkMapMemory vkMapMemory = nullptr;
        PFN_vkUnmapMemory vkUnmapMemory = nullptr;
        PFN_vkCmdPipelineBarrier vkCmdPipelineBarrier = nullptr;
        PFN_vkCmdCopyBufferToImage vkCmdCopyBufferToImage = nullptr;
        PFN_vkCmdCopyImageToBuffer vkCmdCopyImageToBuffer = nullptr;

        ~VkEnv()
        {
            if (device)
            {
                vkDeviceWaitIdle(device);
                if (fence) vkDestroyFence(device, fence, nullptr);
                if (pool) vkDestroyCommandPool(device, pool, nullptr);
                vkDestroyDevice(device, nullptr);
            }
            if (instance) vkDestroyInstance(instance, nullptr);
            if (loader) dlclose(loader);
        }

        template <typename Fn>
        Fn Inst(const char* name) const
        {
            return reinterpret_cast<Fn>(getInstanceProcAddr(instance, name));
        }
        template <typename Fn>
        Fn Dev(const char* name) const
        {
            return reinterpret_cast<Fn>(getDeviceProcAddr(device, name));
        }

        bool Init()
        {
            loader = dlopen("libvulkan.so.1", RTLD_LAZY | RTLD_LOCAL);
            if (!loader)
                return false;
            getInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(loader, "vkGetInstanceProcAddr"));
            auto createInstance = reinterpret_cast<PFN_vkCreateInstance>(getInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance"));
            VkApplicationInfo app{ VK_STRUCTURE_TYPE_APPLICATION_INFO };
            app.pApplicationName = "FrameGenHarness";
            app.apiVersion = VK_API_VERSION_1_3;
            VkInstanceCreateInfo instInfo{ VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
            instInfo.pApplicationInfo = &app;
            if (!CheckVk("vkCreateInstance", createInstance(&instInfo, nullptr, &instance)))
                return false;

            vkDestroyInstance = Inst<PFN_vkDestroyInstance>("vkDestroyInstance");
            auto enumGpus = Inst<PFN_vkEnumeratePhysicalDevices>("vkEnumeratePhysicalDevices");
            auto getProps = Inst<PFN_vkGetPhysicalDeviceProperties>("vkGetPhysicalDeviceProperties");
            auto getMemProps = Inst<PFN_vkGetPhysicalDeviceMemoryProperties>("vkGetPhysicalDeviceMemoryProperties");
            auto getQueues = Inst<PFN_vkGetPhysicalDeviceQueueFamilyProperties>("vkGetPhysicalDeviceQueueFamilyProperties");
            auto createDevice = Inst<PFN_vkCreateDevice>("vkCreateDevice");
            getDeviceProcAddr = Inst<PFN_vkGetDeviceProcAddr>("vkGetDeviceProcAddr");

            uint32_t count = 0;
            if (!CheckVk("enumGpus", enumGpus(instance, &count, nullptr)) || count == 0)
                return false;
            std::vector<VkPhysicalDevice> gpus(count);
            if (!CheckVk("enumGpus", enumGpus(instance, &count, gpus.data())))
                return false;

            auto score = [](VkPhysicalDeviceType t) {
                if (t == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) return 4;
                if (t == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) return 3;
                if (t == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU) return 2;
                if (t == VK_PHYSICAL_DEVICE_TYPE_CPU) return 1;
                return 0;
            };
            int best = -1;
            VkPhysicalDeviceProperties chosen{};
            for (VkPhysicalDevice g : gpus)
            {
                VkPhysicalDeviceProperties p{};
                getProps(g, &p);
                if (score(p.deviceType) > best)
                {
                    best = score(p.deviceType);
                    physicalDevice = g;
                    chosen = p;
                }
            }
            std::printf("Vulkan device: %s (API %u.%u.%u)\n", chosen.deviceName,
                VK_API_VERSION_MAJOR(chosen.apiVersion),
                VK_API_VERSION_MINOR(chosen.apiVersion),
                VK_API_VERSION_PATCH(chosen.apiVersion));

            getMemProps(physicalDevice, &memProps);
            uint32_t famCount = 0;
            getQueues(physicalDevice, &famCount, nullptr);
            std::vector<VkQueueFamilyProperties> fams(famCount);
            getQueues(physicalDevice, &famCount, fams.data());
            bool found = false;
            for (uint32_t i = 0; i < famCount; ++i)
            {
                if ((fams[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT))
                    == (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT))
                {
                    queueFamily = i;
                    found = true;
                    break;
                }
            }
            if (!found)
                return false;

            float prio = 1.0f;
            VkDeviceQueueCreateInfo qInfo{ VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
            qInfo.queueFamilyIndex = queueFamily;
            qInfo.queueCount = 1;
            qInfo.pQueuePriorities = &prio;

            VkPhysicalDeviceTimelineSemaphoreFeatures timeline{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES };
            timeline.timelineSemaphore = VK_TRUE;
            VkPhysicalDeviceFeatures feats{};
            feats.shaderStorageImageExtendedFormats = VK_TRUE;
            feats.shaderStorageImageReadWithoutFormat = VK_TRUE;
            feats.shaderStorageImageWriteWithoutFormat = VK_TRUE;

            VkDeviceCreateInfo devInfo{ VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
            devInfo.pNext = &timeline;
            devInfo.queueCreateInfoCount = 1;
            devInfo.pQueueCreateInfos = &qInfo;
            devInfo.pEnabledFeatures = &feats;
            if (!CheckVk("vkCreateDevice", createDevice(physicalDevice, &devInfo, nullptr, &device)))
                return false;

            vkDestroyDevice = Dev<PFN_vkDestroyDevice>("vkDestroyDevice");
            vkGetDeviceQueue = Dev<PFN_vkGetDeviceQueue>("vkGetDeviceQueue");
            vkCreateCommandPool = Dev<PFN_vkCreateCommandPool>("vkCreateCommandPool");
            vkDestroyCommandPool = Dev<PFN_vkDestroyCommandPool>("vkDestroyCommandPool");
            vkAllocateCommandBuffers = Dev<PFN_vkAllocateCommandBuffers>("vkAllocateCommandBuffers");
            vkBeginCommandBuffer = Dev<PFN_vkBeginCommandBuffer>("vkBeginCommandBuffer");
            vkEndCommandBuffer = Dev<PFN_vkEndCommandBuffer>("vkEndCommandBuffer");
            vkResetCommandBuffer = Dev<PFN_vkResetCommandBuffer>("vkResetCommandBuffer");
            vkCreateFence = Dev<PFN_vkCreateFence>("vkCreateFence");
            vkDestroyFence = Dev<PFN_vkDestroyFence>("vkDestroyFence");
            vkResetFences = Dev<PFN_vkResetFences>("vkResetFences");
            vkWaitForFences = Dev<PFN_vkWaitForFences>("vkWaitForFences");
            vkQueueSubmit = Dev<PFN_vkQueueSubmit>("vkQueueSubmit");
            vkDeviceWaitIdle = Dev<PFN_vkDeviceWaitIdle>("vkDeviceWaitIdle");
            vkCreateImage = Dev<PFN_vkCreateImage>("vkCreateImage");
            vkDestroyImage = Dev<PFN_vkDestroyImage>("vkDestroyImage");
            vkGetImageMemoryRequirements = Dev<PFN_vkGetImageMemoryRequirements>("vkGetImageMemoryRequirements");
            vkBindImageMemory = Dev<PFN_vkBindImageMemory>("vkBindImageMemory");
            vkCreateBuffer = Dev<PFN_vkCreateBuffer>("vkCreateBuffer");
            vkDestroyBuffer = Dev<PFN_vkDestroyBuffer>("vkDestroyBuffer");
            vkGetBufferMemoryRequirements = Dev<PFN_vkGetBufferMemoryRequirements>("vkGetBufferMemoryRequirements");
            vkBindBufferMemory = Dev<PFN_vkBindBufferMemory>("vkBindBufferMemory");
            vkAllocateMemory = Dev<PFN_vkAllocateMemory>("vkAllocateMemory");
            vkFreeMemory = Dev<PFN_vkFreeMemory>("vkFreeMemory");
            vkMapMemory = Dev<PFN_vkMapMemory>("vkMapMemory");
            vkUnmapMemory = Dev<PFN_vkUnmapMemory>("vkUnmapMemory");
            vkCmdPipelineBarrier = Dev<PFN_vkCmdPipelineBarrier>("vkCmdPipelineBarrier");
            vkCmdCopyBufferToImage = Dev<PFN_vkCmdCopyBufferToImage>("vkCmdCopyBufferToImage");
            vkCmdCopyImageToBuffer = Dev<PFN_vkCmdCopyImageToBuffer>("vkCmdCopyImageToBuffer");

            vkGetDeviceQueue(device, queueFamily, 0, &queue);
            VkCommandPoolCreateInfo poolInfo{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
            poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
            poolInfo.queueFamilyIndex = queueFamily;
            if (!CheckVk("vkCreateCommandPool", vkCreateCommandPool(device, &poolInfo, nullptr, &pool)))
                return false;
            VkCommandBufferAllocateInfo allocInfo{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
            allocInfo.commandPool = pool;
            allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            allocInfo.commandBufferCount = 1;
            if (!CheckVk("vkAllocateCommandBuffers", vkAllocateCommandBuffers(device, &allocInfo, &cmd)))
                return false;
            VkFenceCreateInfo fenceInfo{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
            return CheckVk("vkCreateFence", vkCreateFence(device, &fenceInfo, nullptr, &fence));
        }

        uint32_t FindMem(uint32_t bits, VkMemoryPropertyFlags flags) const
        {
            for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i)
                if ((bits & (1u << i)) && (memProps.memoryTypes[i].propertyFlags & flags) == flags)
                    return i;
            return UINT32_MAX;
        }

        bool Begin() const
        {
            VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            return CheckVk("resetCmd", vkResetCommandBuffer(cmd, 0)) && CheckVk("beginCmd", vkBeginCommandBuffer(cmd, &bi));
        }

        bool SubmitAndWait() const
        {
            if (!CheckVk("endCmd", vkEndCommandBuffer(cmd)))
                return false;
            VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
            si.commandBufferCount = 1;
            si.pCommandBuffers = &cmd;
            return CheckVk("resetFence", vkResetFences(device, 1, &fence))
                && CheckVk("submit", vkQueueSubmit(queue, 1, &si, fence))
                && CheckVk("waitFence", vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX));
        }

        void Barrier(VkImage img, VkImageLayout oldL, VkImageLayout newL, VkAccessFlags srcA, VkAccessFlags dstA,
            VkPipelineStageFlags srcS, VkPipelineStageFlags dstS) const
        {
            VkImageMemoryBarrier b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
            b.oldLayout = oldL;
            b.newLayout = newL;
            b.srcAccessMask = srcA;
            b.dstAccessMask = dstA;
            b.image = img;
            b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            vkCmdPipelineBarrier(cmd, srcS, dstS, 0, 0, nullptr, 0, nullptr, 1, &b);
        }
    };

    struct Tex
    {
        VkImage img = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        VkFormat fmt = VK_FORMAT_UNDEFINED;
        uint32_t w = 0, h = 0;

        bool Create(const VkEnv& vk, VkFormat format, uint32_t width, uint32_t height, VkImageUsageFlags usage)
        {
            fmt = format;
            w = width;
            h = height;
            VkImageCreateInfo ci{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
            ci.imageType = VK_IMAGE_TYPE_2D;
            ci.format = format;
            ci.extent = { width, height, 1 };
            ci.mipLevels = 1;
            ci.arrayLayers = 1;
            ci.samples = VK_SAMPLE_COUNT_1_BIT;
            ci.tiling = VK_IMAGE_TILING_OPTIMAL;
            ci.usage = usage;
            if (!CheckVk("createImage", vk.vkCreateImage(vk.device, &ci, nullptr, &img)))
                return false;
            VkMemoryRequirements req{};
            vk.vkGetImageMemoryRequirements(vk.device, img, &req);
            uint32_t type = vk.FindMem(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            if (type == UINT32_MAX)
                type = vk.FindMem(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
            VkMemoryAllocateInfo ai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
            ai.allocationSize = req.size;
            ai.memoryTypeIndex = type;
            return CheckVk("allocImg", vk.vkAllocateMemory(vk.device, &ai, nullptr, &mem))
                && CheckVk("bindImg", vk.vkBindImageMemory(vk.device, img, mem, 0));
        }

        FfxApiResource Resource(uint32_t state) const
        {
            FfxApiResourceDescription desc{};
            desc.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
            desc.format = ffxApiGetSurfaceFormatVK(fmt);
            desc.width = w;
            desc.height = h;
            desc.depth = 1;
            desc.mipCount = 1;
            desc.usage = FFX_API_RESOURCE_USAGE_UAV;
            FfxApiResource r{};
            r.resource = img;
            r.description = desc;
            r.state = state;
            return r;
        }

        void Destroy(const VkEnv& vk)
        {
            if (img) vk.vkDestroyImage(vk.device, img, nullptr);
            if (mem) vk.vkFreeMemory(vk.device, mem, nullptr);
            img = VK_NULL_HANDLE;
            mem = VK_NULL_HANDLE;
        }
    };

    struct Buf
    {
        VkBuffer buf = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;

        bool Create(const VkEnv& vk, VkDeviceSize size, VkBufferUsageFlags usage)
        {
            VkBufferCreateInfo ci{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
            ci.size = size;
            ci.usage = usage;
            if (!CheckVk("createBuf", vk.vkCreateBuffer(vk.device, &ci, nullptr, &buf)))
                return false;
            VkMemoryRequirements req{};
            vk.vkGetBufferMemoryRequirements(vk.device, buf, &req);
            uint32_t type = vk.FindMem(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            VkMemoryAllocateInfo ai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
            ai.allocationSize = req.size;
            ai.memoryTypeIndex = type;
            return CheckVk("allocBuf", vk.vkAllocateMemory(vk.device, &ai, nullptr, &mem))
                && CheckVk("bindBuf", vk.vkBindBufferMemory(vk.device, buf, mem, 0));
        }

        void Destroy(const VkEnv& vk)
        {
            if (buf) vk.vkDestroyBuffer(vk.device, buf, nullptr);
            if (mem) vk.vkFreeMemory(vk.device, mem, nullptr);
            buf = VK_NULL_HANDLE;
            mem = VK_NULL_HANDLE;
        }
    };

    bool RunFrameGenProviderTest(const VkEnv& vk)
    {
        std::printf("\n--- amd_fidelityfx_framegeneration_vk.so provider & interpolation test ---\n");
        const auto fgPath = ExeDir() / "amd_fidelityfx_framegeneration_vk.so";
        dlerror();
        void* mod = dlopen(fgPath.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!mod)
        {
            std::printf("dlopen %s failed: %s\n", fgPath.c_str(), dlerror());
            return false;
        }

        auto ffxCreate = reinterpret_cast<PfnFfxCreateContext>(dlsym(mod, "ffxCreateContext"));
        auto ffxDestroy = reinterpret_cast<PfnFfxDestroyContext>(dlsym(mod, "ffxDestroyContext"));
        auto ffxConfigure = reinterpret_cast<PfnFfxConfigure>(dlsym(mod, "ffxConfigure"));
        auto ffxQuery = reinterpret_cast<PfnFfxQuery>(dlsym(mod, "ffxQuery"));
        auto ffxDispatch = reinterpret_cast<PfnFfxDispatch>(dlsym(mod, "ffxDispatch"));
        if (!ffxCreate || !ffxDestroy || !ffxConfigure || !ffxQuery || !ffxDispatch)
        {
            std::printf("missing FFX API symbol in amd_fidelityfx_framegeneration_vk.so\n");
            dlclose(mod);
            return false;
        }

        VkDeviceContext vkDevCtx{ vk.device, vk.physicalDevice, vk.getDeviceProcAddr };
        auto queryVersion = [&](uint64_t createType, const char* expected) -> uint64_t {
            uint64_t ids[8]{};
            const char* names[8]{};
            uint64_t count = 8;
            ffxQueryDescGetVersions q{};
            q.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
            q.createDescType = createType;
            q.device = &vkDevCtx;
            q.outputCount = &count;
            q.versionIds = ids;
            q.versionNames = names;
            if (ffxQuery(nullptr, &q.header) != FFX_API_RETURN_OK || count == 0)
                return 0;
            for (uint64_t i = 0; i < count; ++i)
            {
                std::printf("  offered (type 0x%llx): %s\n", static_cast<unsigned long long>(createType), names[i]);
                if (names[i] && std::strstr(names[i], expected))
                    return ids[i];
            }
            return 0;
        };

        const uint64_t fgVerId = queryVersion(FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION, "3.1.6");
        const uint64_t scVerId = queryVersion(FFX_API_CREATE_CONTEXT_DESC_TYPE_FGSWAPCHAIN_VK, "3.1.7");
        if (!fgVerId || !scVerId)
        {
            std::printf("expected FG 3.1.6 and SwapchainVK 3.1.7 providers\n");
            dlclose(mod);
            return false;
        }

        ffxOverrideVersion select{ { FFX_API_DESC_TYPE_OVERRIDE_VERSION }, fgVerId };
        ffxCreateBackendVKDesc backend{};
        backend.header = { FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK, &select.header };
        backend.deviceContext = vkDevCtx;
        ffxCreateContextDescFrameGenerationVersion abi{};
        abi.header = { FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION, &backend.header };
        abi.version = FFX_FRAMEGENERATION_VERSION;
        ffxCreateContextDescFrameGenerationHudless hudless{};
        hudless.header = { FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_HUDLESS, &abi.header };
        hudless.hudlessBackBufferFormat = ffxApiGetSurfaceFormatVK(VK_FORMAT_R8G8B8A8_UNORM);
        ffxCreateContextDescFrameGeneration createDesc{};
        createDesc.header = { FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION, &hudless.header };
        createDesc.flags = FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED | FFX_FRAMEGENERATION_ENABLE_DEPTH_INFINITE;
        createDesc.displaySize = { Width, Height };
        createDesc.maxRenderSize = { Width, Height };
        createDesc.backBufferFormat = ffxApiGetSurfaceFormatVK(VK_FORMAT_R8G8B8A8_UNORM);

        ffxContext ctx = nullptr;
        const ffxReturnCode_t cr = ffxCreate(&ctx, &createDesc.header, nullptr);
        std::printf("fg create: %d\n", static_cast<int>(cr));
        if (cr != FFX_API_RETURN_OK || !ctx)
        {
            dlclose(mod);
            return false;
        }

        ffxQueryGetProviderVersion pv{};
        pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
        if (ffxQuery(&ctx, &pv.header) == FFX_API_RETURN_OK && pv.versionName)
            std::printf("active provider version: %s\n", pv.versionName);

        Tex color, depth, motion, outImg;
        Buf upload, zeroBuf, readback;
        auto cleanup = [&]() {
            readback.Destroy(vk);
            zeroBuf.Destroy(vk);
            upload.Destroy(vk);
            outImg.Destroy(vk);
            motion.Destroy(vk);
            depth.Destroy(vk);
            color.Destroy(vk);
            ffxDestroy(&ctx, nullptr);
            dlclose(mod);
        };

        const VkImageUsageFlags inUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
        const VkImageUsageFlags outUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (!color.Create(vk, VK_FORMAT_R8G8B8A8_UNORM, Width, Height, inUsage)
            || !depth.Create(vk, VK_FORMAT_R32_SFLOAT, Width, Height, inUsage)
            || !motion.Create(vk, VK_FORMAT_R16G16_SFLOAT, Width, Height, inUsage)
            || !outImg.Create(vk, VK_FORMAT_R8G8B8A8_UNORM, Width, Height, outUsage))
        {
            cleanup();
            return false;
        }

        const VkDeviceSize bytes = static_cast<VkDeviceSize>(Width) * Height * 4;
        if (!upload.Create(vk, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT)
            || !zeroBuf.Create(vk, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT)
            || !readback.Create(vk, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT))
        {
            cleanup();
            return false;
        }

        void* mapped = nullptr;
        vk.vkMapMemory(vk.device, upload.mem, 0, bytes, 0, &mapped);
        auto* px = static_cast<uint8_t*>(mapped);
        for (uint32_t i = 0; i < Width * Height; ++i)
        {
            px[i * 4 + 0] = 180;
            px[i * 4 + 1] = 140;
            px[i * 4 + 2] = 100;
            px[i * 4 + 3] = 255;
        }
        vk.vkUnmapMemory(vk.device, upload.mem);
        vk.vkMapMemory(vk.device, zeroBuf.mem, 0, bytes, 0, &mapped);
        std::memset(mapped, 0, bytes);
        vk.vkUnmapMemory(vk.device, zeroBuf.mem);

        if (!vk.Begin())
        {
            cleanup();
            return false;
        }
        vk.Barrier(color.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        vk.Barrier(depth.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        vk.Barrier(motion.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy reg{};
        reg.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        reg.imageExtent = { Width, Height, 1 };
        vk.vkCmdCopyBufferToImage(vk.cmd, upload.buf, color.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
        vk.vkCmdCopyBufferToImage(vk.cmd, zeroBuf.buf, depth.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
        vk.vkCmdCopyBufferToImage(vk.cmd, zeroBuf.buf, motion.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
        vk.Barrier(color.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        vk.Barrier(depth.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        vk.Barrier(motion.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        vk.Barrier(outImg.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
            0, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        if (!vk.SubmitAndWait())
        {
            cleanup();
            return false;
        }

        // Configure frame generation enabled (no swapchain callback in headless test).
        for (uint64_t frameId = 1; frameId <= 3; ++frameId)
        {
            ffxConfigureDescFrameGeneration cfg{};
            cfg.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
            cfg.frameGenerationEnabled = true;
            cfg.allowAsyncWorkloads = false;
            cfg.onlyPresentGenerated = false;
            cfg.flags = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;
            cfg.HUDLessColor = color.Resource(FFX_API_RESOURCE_STATE_COMPUTE_READ);
            cfg.generationRect = { 0, 0, static_cast<int32_t>(Width), static_cast<int32_t>(Height) };
            cfg.frameID = frameId;
            const ffxReturnCode_t cfgr = ffxConfigure(&ctx, &cfg.header);
            if (cfgr != FFX_API_RETURN_OK)
            {
                std::printf("fg configure failed on frame %llu: %d\n", static_cast<unsigned long long>(frameId), static_cast<int>(cfgr));
                cleanup();
                return false;
            }

            if (!vk.Begin())
            {
                cleanup();
                return false;
            }
            ffxDispatchDescFrameGenerationPrepareV2 prep{};
            prep.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
            prep.frameID = frameId;
            prep.commandList = vk.cmd;
            prep.renderSize = { Width, Height };
            prep.motionVectorScale = { -static_cast<float>(Width), -static_cast<float>(Height) };
            prep.frameTimeDelta = 16.6667f;
            prep.reset = (frameId == 1);
            prep.cameraNear = 0.1f;
            prep.cameraFar = FLT_MAX;
            prep.cameraFovAngleVertical = 1.0f;
            prep.viewSpaceToMetersFactor = 1.0f;
            prep.cameraUp[1] = 1.0f;
            prep.cameraRight[0] = 1.0f;
            prep.cameraForward[2] = 1.0f;
            prep.depth = depth.Resource(FFX_API_RESOURCE_STATE_COMPUTE_READ);
            prep.motionVectors = motion.Resource(FFX_API_RESOURCE_STATE_COMPUTE_READ);
            const ffxReturnCode_t pr = ffxDispatch(&ctx, &prep.header);
            if (pr != FFX_API_RETURN_OK || !vk.SubmitAndWait())
            {
                std::printf("fg prepare failed on frame %llu: %d\n", static_cast<unsigned long long>(frameId), static_cast<int>(pr));
                cleanup();
                return false;
            }

            if (!vk.Begin())
            {
                cleanup();
                return false;
            }
            ffxDispatchDescFrameGeneration gen{};
            gen.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION;
            gen.commandList = vk.cmd;
            gen.presentColor = color.Resource(FFX_API_RESOURCE_STATE_COMPUTE_READ);
            gen.outputs[0] = outImg.Resource(FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
            gen.numGeneratedFrames = 1;
            gen.reset = (frameId == 1);
            gen.backbufferTransferFunction = FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
            gen.minMaxLuminance[0] = 0.0f;
            gen.minMaxLuminance[1] = 1.0f;
            gen.generationRect = { 0, 0, static_cast<int32_t>(Width), static_cast<int32_t>(Height) };
            gen.frameID = frameId;
            const ffxReturnCode_t gr = ffxDispatch(&ctx, &gen.header);
            if (gr != FFX_API_RETURN_OK || !vk.SubmitAndWait())
            {
                std::printf("fg dispatch failed on frame %llu: %d\n", static_cast<unsigned long long>(frameId), static_cast<int>(gr));
                cleanup();
                return false;
            }
        }

        // Read back interpolated frame to verify non-blank output.
        if (!vk.Begin())
        {
            cleanup();
            return false;
        }
        vk.Barrier(outImg.img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        vk.vkCmdCopyImageToBuffer(vk.cmd, outImg.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.buf, 1, &reg);
        if (!vk.SubmitAndWait())
        {
            cleanup();
            return false;
        }
        vk.vkMapMemory(vk.device, readback.mem, 0, bytes, 0, &mapped);
        const auto* outPx = static_cast<const uint8_t*>(mapped);
        double sum = 0.0;
        for (uint32_t i = 0; i < Width * Height; ++i)
            sum += (outPx[i * 4 + 0] + outPx[i * 4 + 1] + outPx[i * 4 + 2]) / 3.0;
        const double mean = sum / (Width * Height);
        vk.vkUnmapMemory(vk.device, readback.mem);
        std::printf("interpolated output mean: %.2f (input mean 140.00)\n", mean);

        cleanup();
        return mean > 100.0 && mean < 180.0;
    }
}

int main()
{
    if (!CheckPluginAbi())
    {
        std::printf("\nFAILED\n");
        return 1;
    }

    VkEnv vk;
    if (!vk.Init())
    {
        std::printf("\nFAILED\n");
        return 1;
    }

    const bool ok = RunFrameGenProviderTest(vk);
    std::printf(ok ? "\nPASSED\n" : "\nFAILED\n");
    return ok ? 0 : 1;
}
