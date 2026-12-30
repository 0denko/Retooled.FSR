#pragma once

// Linux compatibility header force-included when building the MIT-licensed FidelityFX SDK 2.4.0
// FSR 3.1.6 Vulkan Frame Generation + Swapchain provider (amd_fidelityfx_framegeneration_vk.so).
// Supplies POSIX equivalents for the Win32 synchronization/thread/timer primitives used by
// FrameInterpolationSwapchainVK.cpp and dynamic libvulkan.so.1 thunks (zero DT_NEEDED).

#include "ffx_linux_compat.h"

#if !defined(_WIN32)

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <ctime>
#include <mutex>
#include <thread>
#include <unistd.h>

// ---- Win32 scalar types & constants ----
using BOOL = int;
using DWORD = uint32_t;
using UINT = uint32_t;
using UINT64 = uint64_t;
using INT64 = int64_t;
using LONG = int32_t;
using LONGLONG = int64_t;
using LPVOID = void*;
using LPCVOID = const void*;
using LPCWSTR = const wchar_t*;
using LPCSTR = const char*;
using SIZE_T = size_t;

#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif
#ifndef WINAPI
#define WINAPI
#endif
#ifndef APIENTRY
#define APIENTRY
#endif
#ifndef INFINITE
#define INFINITE 0xFFFFFFFFu
#endif
#ifndef WAIT_OBJECT_0
#define WAIT_OBJECT_0 0u
#endif
#ifndef WAIT_TIMEOUT
#define WAIT_TIMEOUT 258u
#endif
#ifndef WAIT_FAILED
#define WAIT_FAILED 0xFFFFFFFFu
#endif
#ifndef THREAD_PRIORITY_HIGHEST
#define THREAD_PRIORITY_HIGHEST 2
#endif
#ifndef THREAD_PRIORITY_TIME_CRITICAL
#define THREAD_PRIORITY_TIME_CRITICAL 15
#endif
#ifndef TEXT
#define TEXT(x) x
#endif
#ifndef ZeroMemory
#define ZeroMemory(ptr, size) std::memset((ptr), 0, (size))
#endif

union LARGE_INTEGER
{
    struct
    {
        uint32_t LowPart;
        int32_t HighPart;
    };
    int64_t QuadPart;
};

// ---- CRITICAL_SECTION via std::recursive_mutex ----
struct CRITICAL_SECTION
{
    std::recursive_mutex* mtx = nullptr;
};

inline void InitializeCriticalSection(CRITICAL_SECTION* cs)
{
    if (cs && !cs->mtx)
        cs->mtx = new std::recursive_mutex();
}

inline void DeleteCriticalSection(CRITICAL_SECTION* cs)
{
    if (cs && cs->mtx)
    {
        delete cs->mtx;
        cs->mtx = nullptr;
    }
}

inline void EnterCriticalSection(CRITICAL_SECTION* cs)
{
    if (cs)
    {
        if (!cs->mtx)
            cs->mtx = new std::recursive_mutex();
        cs->mtx->lock();
    }
}

inline void LeaveCriticalSection(CRITICAL_SECTION* cs)
{
    if (cs && cs->mtx)
        cs->mtx->unlock();
}

// ---- HANDLE wrapper for Win32 Event & Thread objects ----
namespace ffx_linux_sync
{
    enum class Kind
    {
        Event,
        Thread,
    };

    struct HandleObj
    {
        Kind kind;
        bool manualReset = false;
        bool signaled = false;
        std::mutex mtx;
        std::condition_variable cv;
        std::thread thread;

        explicit HandleObj(Kind k) : kind(k) {}
    };
}

using HANDLE = ffx_linux_sync::HandleObj*;
using LPTHREAD_START_ROUTINE = DWORD (*)(LPVOID);

inline HANDLE CreateEvent(void*, BOOL manualReset, BOOL initialState, const char*)
{
    auto* obj = new ffx_linux_sync::HandleObj(ffx_linux_sync::Kind::Event);
    obj->manualReset = manualReset != 0;
    obj->signaled = initialState != 0;
    return obj;
}

inline HANDLE CreateEvent(void* sa, BOOL manualReset, BOOL initialState, const wchar_t*)
{
    return CreateEvent(sa, manualReset, initialState, static_cast<const char*>(nullptr));
}

inline BOOL SetEvent(HANDLE h)
{
    if (!h || h->kind != ffx_linux_sync::Kind::Event)
        return FALSE;
    {
        std::lock_guard<std::mutex> lock(h->mtx);
        h->signaled = true;
    }
    if (h->manualReset)
        h->cv.notify_all();
    else
        h->cv.notify_one();
    return TRUE;
}

inline BOOL ResetEvent(HANDLE h)
{
    if (!h || h->kind != ffx_linux_sync::Kind::Event)
        return FALSE;
    std::lock_guard<std::mutex> lock(h->mtx);
    h->signaled = false;
    return TRUE;
}

inline HANDLE CreateThread(void*, SIZE_T, LPTHREAD_START_ROUTINE start, LPVOID param, DWORD, DWORD* threadId)
{
    if (threadId)
        *threadId = 0;
    auto* obj = new ffx_linux_sync::HandleObj(ffx_linux_sync::Kind::Thread);
    obj->thread = std::thread([start, param]() {
        if (start)
            start(param);
    });
    return obj;
}

inline DWORD WaitForSingleObject(HANDLE h, DWORD ms)
{
    if (!h)
        return WAIT_FAILED;
    if (h->kind == ffx_linux_sync::Kind::Thread)
    {
        if (h->thread.joinable())
            h->thread.join();
        return WAIT_OBJECT_0;
    }
    std::unique_lock<std::mutex> lock(h->mtx);
    if (ms == INFINITE)
    {
        h->cv.wait(lock, [&]() { return h->signaled; });
    }
    else if (ms == 0)
    {
        if (!h->signaled)
            return WAIT_TIMEOUT;
    }
    else
    {
        if (!h->cv.wait_for(lock, std::chrono::milliseconds(ms), [&]() { return h->signaled; }))
            return WAIT_TIMEOUT;
    }
    if (!h->manualReset)
        h->signaled = false;
    return WAIT_OBJECT_0;
}

inline BOOL CloseHandle(HANDLE h)
{
    if (!h)
        return FALSE;
    if (h->kind == ffx_linux_sync::Kind::Thread && h->thread.joinable())
        h->thread.detach();
    delete h;
    return TRUE;
}

inline HANDLE GetCurrentThread() { return nullptr; }
inline BOOL SetThreadPriority(HANDLE, int) { return TRUE; }
inline long SetThreadDescription(HANDLE, const wchar_t*) { return 0; }
inline uint32_t timeBeginPeriod(uint32_t) { return 0; }
inline uint32_t timeEndPeriod(uint32_t) { return 0; }

inline void Sleep(DWORD ms)
{
    if (ms == 0)
    {
        std::this_thread::yield();
        return;
    }
    struct timespec ts{};
    ts.tv_sec = static_cast<time_t>(ms / 1000u);
    ts.tv_nsec = static_cast<long>((ms % 1000u) * 1000000u);
    nanosleep(&ts, nullptr);
}

inline BOOL QueryPerformanceFrequency(LARGE_INTEGER* freq)
{
    if (freq)
        freq->QuadPart = 1000000000LL;
    return TRUE;
}

inline BOOL QueryPerformanceCounter(LARGE_INTEGER* counter)
{
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    if (counter)
        counter->QuadPart = static_cast<int64_t>(ts.tv_sec) * 1000000000LL + static_cast<int64_t>(ts.tv_nsec);
    return TRUE;
}

// ---- Dynamic Vulkan thunks for FrameInterpolationSwapchainVK ----
#if defined(VK_NO_PROTOTYPES)

static inline void vkGetPhysicalDeviceQueueFamilyProperties(
    VkPhysicalDevice physicalDevice, uint32_t* pCount, VkQueueFamilyProperties* pProps)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkGetPhysicalDeviceQueueFamilyProperties>("vkGetPhysicalDeviceQueueFamilyProperties");
    if (fn) fn(physicalDevice, pCount, pProps);
}

static inline VkResult vkGetPhysicalDeviceSurfaceSupportKHR(
    VkPhysicalDevice physicalDevice, uint32_t queueFamilyIndex, VkSurfaceKHR surface, VkBool32* pSupported)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkGetPhysicalDeviceSurfaceSupportKHR>("vkGetPhysicalDeviceSurfaceSupportKHR");
    return fn ? fn(physicalDevice, queueFamilyIndex, surface, pSupported) : VK_ERROR_INITIALIZATION_FAILED;
}

static inline VkResult vkCreateSwapchainKHR(
    VkDevice device, const VkSwapchainCreateInfoKHR* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkSwapchainKHR* pSwapchain)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkCreateSwapchainKHR>("vkCreateSwapchainKHR");
    return fn ? fn(device, pCreateInfo, pAllocator, pSwapchain) : VK_ERROR_INITIALIZATION_FAILED;
}

static inline void vkDestroySwapchainKHR(
    VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* pAllocator)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkDestroySwapchainKHR>("vkDestroySwapchainKHR");
    if (fn) fn(device, swapchain, pAllocator);
}

static inline VkResult vkGetSwapchainImagesKHR(
    VkDevice device, VkSwapchainKHR swapchain, uint32_t* pCount, VkImage* pImages)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkGetSwapchainImagesKHR>("vkGetSwapchainImagesKHR");
    return fn ? fn(device, swapchain, pCount, pImages) : VK_ERROR_INITIALIZATION_FAILED;
}

static inline VkResult vkAcquireNextImageKHR(
    VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t* pImageIndex)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkAcquireNextImageKHR>("vkAcquireNextImageKHR");
    return fn ? fn(device, swapchain, timeout, semaphore, fence, pImageIndex) : VK_ERROR_INITIALIZATION_FAILED;
}

static inline VkResult vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pPresentInfo)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkQueuePresentKHR>("vkQueuePresentKHR");
    return fn ? fn(queue, pPresentInfo) : VK_ERROR_INITIALIZATION_FAILED;
}

static inline VkResult vkQueueSubmit(VkQueue queue, uint32_t submitCount, const VkSubmitInfo* pSubmits, VkFence fence)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkQueueSubmit>("vkQueueSubmit");
    return fn ? fn(queue, submitCount, pSubmits, fence) : VK_ERROR_INITIALIZATION_FAILED;
}

static inline VkResult vkQueueWaitIdle(VkQueue queue)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkQueueWaitIdle>("vkQueueWaitIdle");
    return fn ? fn(queue) : VK_ERROR_INITIALIZATION_FAILED;
}

static inline VkResult vkDeviceWaitIdle(VkDevice device)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkDeviceWaitIdle>("vkDeviceWaitIdle");
    return fn ? fn(device) : VK_ERROR_INITIALIZATION_FAILED;
}

static inline VkResult vkCreateCommandPool(
    VkDevice device, const VkCommandPoolCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkCommandPool* pPool)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkCreateCommandPool>("vkCreateCommandPool");
    return fn ? fn(device, pCreateInfo, pAllocator, pPool) : VK_ERROR_INITIALIZATION_FAILED;
}

static inline void vkDestroyCommandPool(VkDevice device, VkCommandPool pool, const VkAllocationCallbacks* pAllocator)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkDestroyCommandPool>("vkDestroyCommandPool");
    if (fn) fn(device, pool, pAllocator);
}

static inline VkResult vkResetCommandPool(VkDevice device, VkCommandPool pool, VkCommandPoolResetFlags flags)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkResetCommandPool>("vkResetCommandPool");
    return fn ? fn(device, pool, flags) : VK_ERROR_INITIALIZATION_FAILED;
}

static inline VkResult vkAllocateCommandBuffers(
    VkDevice device, const VkCommandBufferAllocateInfo* pAllocateInfo, VkCommandBuffer* pCommandBuffers)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkAllocateCommandBuffers>("vkAllocateCommandBuffers");
    return fn ? fn(device, pAllocateInfo, pCommandBuffers) : VK_ERROR_INITIALIZATION_FAILED;
}

static inline void vkFreeCommandBuffers(
    VkDevice device, VkCommandPool pool, uint32_t count, const VkCommandBuffer* pCommandBuffers)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkFreeCommandBuffers>("vkFreeCommandBuffers");
    if (fn) fn(device, pool, count, pCommandBuffers);
}

static inline VkResult vkBeginCommandBuffer(VkCommandBuffer cmd, const VkCommandBufferBeginInfo* pBeginInfo)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkBeginCommandBuffer>("vkBeginCommandBuffer");
    return fn ? fn(cmd, pBeginInfo) : VK_ERROR_INITIALIZATION_FAILED;
}

static inline VkResult vkEndCommandBuffer(VkCommandBuffer cmd)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkEndCommandBuffer>("vkEndCommandBuffer");
    return fn ? fn(cmd) : VK_ERROR_INITIALIZATION_FAILED;
}

static inline VkResult vkResetCommandBuffer(VkCommandBuffer cmd, VkCommandBufferResetFlags flags)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkResetCommandBuffer>("vkResetCommandBuffer");
    return fn ? fn(cmd, flags) : VK_ERROR_INITIALIZATION_FAILED;
}

static inline VkResult vkCreateSemaphore(
    VkDevice device, const VkSemaphoreCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkSemaphore* pSemaphore)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkCreateSemaphore>("vkCreateSemaphore");
    return fn ? fn(device, pCreateInfo, pAllocator, pSemaphore) : VK_ERROR_INITIALIZATION_FAILED;
}

static inline void vkDestroySemaphore(VkDevice device, VkSemaphore semaphore, const VkAllocationCallbacks* pAllocator)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkDestroySemaphore>("vkDestroySemaphore");
    if (fn) fn(device, semaphore, pAllocator);
}

static inline VkResult vkWaitSemaphores(VkDevice device, const VkSemaphoreWaitInfo* pWaitInfo, uint64_t timeout)
{
    static auto fn = []() {
        auto f = ffx_linux_vk::Resolve<PFN_vkWaitSemaphores>("vkWaitSemaphores");
        return f ? f : ffx_linux_vk::Resolve<PFN_vkWaitSemaphores>("vkWaitSemaphoresKHR");
    }();
    return fn ? fn(device, pWaitInfo, timeout) : VK_ERROR_INITIALIZATION_FAILED;
}

static inline VkResult vkGetSemaphoreCounterValue(VkDevice device, VkSemaphore semaphore, uint64_t* pValue)
{
    static auto fn = []() {
        auto f = ffx_linux_vk::Resolve<PFN_vkGetSemaphoreCounterValue>("vkGetSemaphoreCounterValue");
        return f ? f : ffx_linux_vk::Resolve<PFN_vkGetSemaphoreCounterValue>("vkGetSemaphoreCounterValueKHR");
    }();
    return fn ? fn(device, semaphore, pValue) : VK_ERROR_INITIALIZATION_FAILED;
}

static inline void vkFreeMemory(VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks* pAllocator)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkFreeMemory>("vkFreeMemory");
    if (fn) fn(device, memory, pAllocator);
}

static inline VkResult vkBindImageMemory(VkDevice device, VkImage image, VkDeviceMemory memory, VkDeviceSize offset)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkBindImageMemory>("vkBindImageMemory");
    return fn ? fn(device, image, memory, offset) : VK_ERROR_INITIALIZATION_FAILED;
}

static inline VkResult vkBindBufferMemory(VkDevice device, VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize offset)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkBindBufferMemory>("vkBindBufferMemory");
    return fn ? fn(device, buffer, memory, offset) : VK_ERROR_INITIALIZATION_FAILED;
}

static inline VkResult vkMapMemory(
    VkDevice device, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size, VkMemoryMapFlags flags, void** ppData)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkMapMemory>("vkMapMemory");
    return fn ? fn(device, memory, offset, size, flags, ppData) : VK_ERROR_INITIALIZATION_FAILED;
}

static inline VkResult vkCreateImageView(
    VkDevice device, const VkImageViewCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkImageView* pView)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkCreateImageView>("vkCreateImageView");
    return fn ? fn(device, pCreateInfo, pAllocator, pView) : VK_ERROR_INITIALIZATION_FAILED;
}

static inline void vkDestroyImageView(VkDevice device, VkImageView view, const VkAllocationCallbacks* pAllocator)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkDestroyImageView>("vkDestroyImageView");
    if (fn) fn(device, view, pAllocator);
}

static inline VkResult vkCreateShaderModule(
    VkDevice device, const VkShaderModuleCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkShaderModule* pModule)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkCreateShaderModule>("vkCreateShaderModule");
    return fn ? fn(device, pCreateInfo, pAllocator, pModule) : VK_ERROR_INITIALIZATION_FAILED;
}

static inline void vkDestroyShaderModule(VkDevice device, VkShaderModule module, const VkAllocationCallbacks* pAllocator)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkDestroyShaderModule>("vkDestroyShaderModule");
    if (fn) fn(device, module, pAllocator);
}

static inline VkResult vkCreateDescriptorSetLayout(
    VkDevice device, const VkDescriptorSetLayoutCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkDescriptorSetLayout* pLayout)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkCreateDescriptorSetLayout>("vkCreateDescriptorSetLayout");
    return fn ? fn(device, pCreateInfo, pAllocator, pLayout) : VK_ERROR_INITIALIZATION_FAILED;
}

static inline void vkDestroyDescriptorSetLayout(
    VkDevice device, VkDescriptorSetLayout layout, const VkAllocationCallbacks* pAllocator)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkDestroyDescriptorSetLayout>("vkDestroyDescriptorSetLayout");
    if (fn) fn(device, layout, pAllocator);
}

static inline VkResult vkCreateDescriptorPool(
    VkDevice device, const VkDescriptorPoolCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkDescriptorPool* pPool)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkCreateDescriptorPool>("vkCreateDescriptorPool");
    return fn ? fn(device, pCreateInfo, pAllocator, pPool) : VK_ERROR_INITIALIZATION_FAILED;
}

static inline void vkDestroyDescriptorPool(
    VkDevice device, VkDescriptorPool pool, const VkAllocationCallbacks* pAllocator)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkDestroyDescriptorPool>("vkDestroyDescriptorPool");
    if (fn) fn(device, pool, pAllocator);
}

static inline VkResult vkAllocateDescriptorSets(
    VkDevice device, const VkDescriptorSetAllocateInfo* pAllocateInfo, VkDescriptorSet* pDescriptorSets)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkAllocateDescriptorSets>("vkAllocateDescriptorSets");
    return fn ? fn(device, pAllocateInfo, pDescriptorSets) : VK_ERROR_INITIALIZATION_FAILED;
}

static inline VkResult vkFreeDescriptorSets(
    VkDevice device, VkDescriptorPool pool, uint32_t count, const VkDescriptorSet* pDescriptorSets)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkFreeDescriptorSets>("vkFreeDescriptorSets");
    return fn ? fn(device, pool, count, pDescriptorSets) : VK_ERROR_INITIALIZATION_FAILED;
}

static inline void vkUpdateDescriptorSets(
    VkDevice device, uint32_t writeCount, const VkWriteDescriptorSet* pWrites, uint32_t copyCount, const VkCopyDescriptorSet* pCopies)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkUpdateDescriptorSets>("vkUpdateDescriptorSets");
    if (fn) fn(device, writeCount, pWrites, copyCount, pCopies);
}

static inline VkResult vkCreatePipelineLayout(
    VkDevice device, const VkPipelineLayoutCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkPipelineLayout* pLayout)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkCreatePipelineLayout>("vkCreatePipelineLayout");
    return fn ? fn(device, pCreateInfo, pAllocator, pLayout) : VK_ERROR_INITIALIZATION_FAILED;
}

static inline void vkDestroyPipelineLayout(
    VkDevice device, VkPipelineLayout layout, const VkAllocationCallbacks* pAllocator)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkDestroyPipelineLayout>("vkDestroyPipelineLayout");
    if (fn) fn(device, layout, pAllocator);
}

static inline VkResult vkCreateRenderPass(
    VkDevice device, const VkRenderPassCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkRenderPass* pRenderPass)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkCreateRenderPass>("vkCreateRenderPass");
    return fn ? fn(device, pCreateInfo, pAllocator, pRenderPass) : VK_ERROR_INITIALIZATION_FAILED;
}

static inline void vkDestroyRenderPass(
    VkDevice device, VkRenderPass renderPass, const VkAllocationCallbacks* pAllocator)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkDestroyRenderPass>("vkDestroyRenderPass");
    if (fn) fn(device, renderPass, pAllocator);
}

static inline VkResult vkCreateFramebuffer(
    VkDevice device, const VkFramebufferCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkFramebuffer* pFramebuffer)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkCreateFramebuffer>("vkCreateFramebuffer");
    return fn ? fn(device, pCreateInfo, pAllocator, pFramebuffer) : VK_ERROR_INITIALIZATION_FAILED;
}

static inline void vkDestroyFramebuffer(
    VkDevice device, VkFramebuffer framebuffer, const VkAllocationCallbacks* pAllocator)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkDestroyFramebuffer>("vkDestroyFramebuffer");
    if (fn) fn(device, framebuffer, pAllocator);
}

static inline VkResult vkCreateGraphicsPipelines(
    VkDevice device, VkPipelineCache cache, uint32_t count, const VkGraphicsPipelineCreateInfo* pCreateInfos,
    const VkAllocationCallbacks* pAllocator, VkPipeline* pPipelines)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkCreateGraphicsPipelines>("vkCreateGraphicsPipelines");
    return fn ? fn(device, cache, count, pCreateInfos, pAllocator, pPipelines) : VK_ERROR_INITIALIZATION_FAILED;
}

static inline void vkDestroyPipeline(VkDevice device, VkPipeline pipeline, const VkAllocationCallbacks* pAllocator)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkDestroyPipeline>("vkDestroyPipeline");
    if (fn) fn(device, pipeline, pAllocator);
}

static inline void vkCmdPipelineBarrier(
    VkCommandBuffer cmd, VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage, VkDependencyFlags depFlags,
    uint32_t memCount, const VkMemoryBarrier* pMem, uint32_t bufCount, const VkBufferMemoryBarrier* pBuf,
    uint32_t imgCount, const VkImageMemoryBarrier* pImg)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkCmdPipelineBarrier>("vkCmdPipelineBarrier");
    if (fn) fn(cmd, srcStage, dstStage, depFlags, memCount, pMem, bufCount, pBuf, imgCount, pImg);
}

static inline void vkCmdCopyImage(
    VkCommandBuffer cmd, VkImage src, VkImageLayout srcLayout, VkImage dst, VkImageLayout dstLayout,
    uint32_t regionCount, const VkImageCopy* pRegions)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkCmdCopyImage>("vkCmdCopyImage");
    if (fn) fn(cmd, src, srcLayout, dst, dstLayout, regionCount, pRegions);
}

static inline void vkCmdBeginRenderPass(
    VkCommandBuffer cmd, const VkRenderPassBeginInfo* pBeginInfo, VkSubpassContents contents)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkCmdBeginRenderPass>("vkCmdBeginRenderPass");
    if (fn) fn(cmd, pBeginInfo, contents);
}

static inline void vkCmdEndRenderPass(VkCommandBuffer cmd)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkCmdEndRenderPass>("vkCmdEndRenderPass");
    if (fn) fn(cmd);
}

static inline void vkCmdBindPipeline(VkCommandBuffer cmd, VkPipelineBindPoint bindPoint, VkPipeline pipeline)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkCmdBindPipeline>("vkCmdBindPipeline");
    if (fn) fn(cmd, bindPoint, pipeline);
}

static inline void vkCmdBindDescriptorSets(
    VkCommandBuffer cmd, VkPipelineBindPoint bindPoint, VkPipelineLayout layout, uint32_t firstSet, uint32_t setCount,
    const VkDescriptorSet* pSets, uint32_t dynOffsetCount, const uint32_t* pDynOffsets)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkCmdBindDescriptorSets>("vkCmdBindDescriptorSets");
    if (fn) fn(cmd, bindPoint, layout, firstSet, setCount, pSets, dynOffsetCount, pDynOffsets);
}

static inline void vkCmdSetViewport(VkCommandBuffer cmd, uint32_t first, uint32_t count, const VkViewport* pViewports)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkCmdSetViewport>("vkCmdSetViewport");
    if (fn) fn(cmd, first, count, pViewports);
}

static inline void vkCmdSetScissor(VkCommandBuffer cmd, uint32_t first, uint32_t count, const VkRect2D* pScissors)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkCmdSetScissor>("vkCmdSetScissor");
    if (fn) fn(cmd, first, count, pScissors);
}

static inline void vkCmdDraw(
    VkCommandBuffer cmd, uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex, uint32_t firstInstance)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkCmdDraw>("vkCmdDraw");
    if (fn) fn(cmd, vertexCount, instanceCount, firstVertex, firstInstance);
}

#endif // VK_NO_PROTOTYPES

#endif // !_WIN32
