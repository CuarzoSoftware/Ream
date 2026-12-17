#include <CZ/Core/Utils/CZStringUtils.h>
#include <CZ/Ream/DRM/RDRMPlatformHandle.h>
#include <CZ/Ream/SK/RSKContext.h>
#include <CZ/Ream/VK/RVKDevice.h>
#include <CZ/Ream/VK/RVKCore.h>
#include <CZ/Ream/VK/RVKFormat.h>
#include <CZ/Ream/VK/RVKPipeline.h>
#include <CZ/Ream/VK/RVKPainter.h>

#include <CZ/skia/gpu/ganesh/vk/GrVkDirectContext.h>
#include <CZ/skia/gpu/vk/VulkanBackendContext.h>

#include <fcntl.h>
#include <cstring>
#include <algorithm>
#include <memory>
#include <optional>
#include <gbm.h>
#include <sys/sysmacros.h>
#include <sys/stat.h>
#include <xf86drm.h>
#include <drm_fourcc.h>

using namespace CZ;

static std::atomic<UInt64> s_deviceIds { 0 }; // See findStream()

// -----------------------------------------------------------------------------
// Skia helper that is compiled into libcz-skia but whose header is not exposed.
// skgpu::VulkanMemoryAllocators::Make() builds an AMD-VMA-backed allocator from a
// VulkanBackendContext. The skgpu::ThreadSafe enum is also internal; it is a plain
// `enum class : bool` so this local declaration is ABI-compatible for the call.
// -----------------------------------------------------------------------------
namespace skgpu
{
    enum class ThreadSafe : bool { kNo = false, kYes = true };
    namespace VulkanMemoryAllocators
    {
        sk_sp<VulkanMemoryAllocator> Make(const VulkanBackendContext &, ThreadSafe, std::optional<size_t>);
    }
}

bool RVKDevice::hasExtension(const char *extension) const noexcept
{
    for (const auto &ext : m_extensions)
        if (strcmp(ext.extensionName, extension) == 0)
            return true;
    return false;
}

RVKDevice *RVKDevice::Make(RVKCore &core, VkPhysicalDevice physicalDevice) noexcept
{
    auto device { new RVKDevice(core, physicalDevice) };

    if (device->init())
        return device;

    delete device;
    return nullptr;
}

RVKDevice::RVKDevice(RVKCore &core, VkPhysicalDevice physicalDevice) noexcept :
    RDevice(core),
    m_physicalDevice(physicalDevice)
{
    m_mainThread = std::this_thread::get_id();
    m_uid = ++s_deviceIds;
}

RVKDevice::~RVKDevice() noexcept
{
    if (m_device != VK_NULL_HANDLE)
    {
        // Render threads are stopped: every stream can be sent
        for (auto &[thread, stream] : m_streams)
        {
            std::lock_guard<std::mutex> lock { stream->mutex };
            sendStreamLocked(*stream);
            std::lock_guard<std::mutex> queueLock { m_queueMutex };
            handOverWaitsLocked(*stream); // Consumed (and destroyed) by the last submission
        }

        flushBatch();
        vkDeviceWaitIdle(m_device);

        // All fences are signalled after idle: run every pending deferred cleanup, then destroy.
        {
            // Device teardown: render threads are stopped, so draining every thread's entries from
            // here is safe (no concurrent pool access).
            std::vector<Garbage> garbage;
            const auto take = [&](GarbageList &list)
            {
                std::lock_guard<std::mutex> lock { list.mutex };
                for (auto &g : list.items)
                    garbage.emplace_back(std::move(g));
                list.items.clear();
                list.blocking.reset();
            };

            take(m_anyGarbage);
            for (auto &[thread, stream] : m_streams)
                take(stream->garbage);

            for (auto &g : garbage)
                g.cleanup();
        }

        {
            std::lock_guard<std::mutex> lock { m_skContextsMutex };
            m_skContexts.clear();
        }
        m_pipelines.reset();
        m_skContext.reset();

        {
            std::lock_guard<std::mutex> lock { s_skQueuesMutex };
            std::erase_if(s_skQueues, [this](const auto &e) { return e.second == this; });
        }
        m_allocator.reset();

        // Destroy any pending-wait semaphores never consumed by a submission.
        for (auto &pw : m_pendingWaits)
            if (pw.second)
                vkDestroySemaphore(m_device, pw.first, nullptr);
        m_pendingWaits.clear();

        if (m_commandPool != VK_NULL_HANDLE)
            vkDestroyCommandPool(m_device, m_commandPool, nullptr);

        if (m_syncSemaphore != VK_NULL_HANDLE)
            vkDestroySemaphore(m_device, m_syncSemaphore, nullptr);
        m_syncTimeline.reset();

        // Recycled per-pass resources (render threads stopped)
        {
            std::lock_guard<std::mutex> lock { m_recycleMutex };

            for (auto &[thread, cmds] : m_freeCmds)
                for (const auto &c : cmds)
                    vkDestroyCommandPool(m_device, c.pool, nullptr); // Frees its command buffer too

            for (const auto &v : m_freeVbos)
            {
                vkUnmapMemory(m_device, v.memory);
                vkFreeMemory(m_device, v.memory, nullptr);
                vkDestroyBuffer(m_device, v.buffer, nullptr);
            }

            for (VkDescriptorPool p : m_freeDescPools)
                vkDestroyDescriptorPool(m_device, p, nullptr);

            m_freeCmds.clear();
            m_freeVbos.clear();
            m_freeDescPools.clear();
        }

        vkDestroyDevice(m_device, nullptr);
        m_device = VK_NULL_HANDLE;
    }
}

std::shared_ptr<RPainter> RVKDevice::makePainter(std::shared_ptr<RSurface> surface) noexcept
{
    if (!surface || !pipelines())
        return {};
    return std::shared_ptr<RPainter>(new RVKPainter(surface, this));
}

RVKPipeline *RVKDevice::pipelines() noexcept
{
    std::lock_guard<std::mutex> lock { m_pipelinesMutex };
    if (!m_pipelines)
        m_pipelines = RVKPipeline::Make(this);
    return m_pipelines.get();
}

void RVKDevice::wait() noexcept
{
    if (m_device == VK_NULL_HANDLE)
        return;

    // Everything recorded so far: every stream not recording a pass
    {
        std::vector<Stream*> streams;
        {
            std::lock_guard<std::mutex> lock { m_streamsMutex };
            for (auto &[thread, stream] : m_streams)
                streams.push_back(stream.get());
        }

        for (Stream *s : streams)
        {
            if (s->owner == std::this_thread::get_id())
            {
                sendOwnStream();
                continue;
            }

            std::unique_lock<std::mutex> lock { s->mutex, std::try_to_lock };
            if (lock.owns_lock())
                sendStreamLocked(*s);
        }
    }

    std::lock_guard<std::mutex> lock { m_queueMutex };
    flushBatchLocked();
    vkDeviceWaitIdle(m_device);
}

static std::atomic<UInt64> s_fenceSerials { 0 };

RVKDevice::Fence::Fence(VkDevice d, VkFence f) noexcept :
    device(d), fence(f), serial(++s_fenceSerials) {}

void RVKDevice::pushGarbage(Garbage &&garbage) const noexcept
{
    GarbageList &list { garbage.owner == std::thread::id {} ? m_anyGarbage : findStream(garbage.owner, true)->garbage };
    std::lock_guard<std::mutex> lock { list.mutex };
    list.items.emplace_back(std::move(garbage));
}

void RVKDevice::drainGarbage(GarbageList &list) const noexcept
{
    const auto done = [this](Fence *f) -> bool
    {
        if (!f || f->fence == VK_NULL_HANDLE || f->signaled)
            return true;

        if (vkGetFenceStatus(m_device, f->fence) == VK_SUCCESS)
            return f->signaled = true;

        return false;
    };

    std::vector<Garbage> ready;

    {
        std::lock_guard<std::mutex> lock { list.mutex };

        if (list.items.empty())
            return;

        // Nothing newer than a pending fence can be done
        if (list.blocking && !done(list.blocking.get()))
            return;

        list.blocking.reset();

        for (size_t i = 0; i < list.items.size();)
        {
            auto &g { list.items[i] };

            if (done(g.fence.get()))
            {
                ready.emplace_back(std::move(g));
                list.items[i] = std::move(list.items.back());
                list.items.pop_back();
            }
            else
            {
                if (!list.blocking || g.fence->serial < list.blocking->serial)
                    list.blocking = g.fence;
                i++;
            }
        }
    }

    // Outside the lock: cleanups may take other locks (e.g. the queue's)
    for (auto &g : ready)
        g.cleanup();
}

void RVKDevice::clearGarbage() noexcept
{
    if (m_device == VK_NULL_HANDLE)
        return;

    // Only free resources on the thread that created them (command-pool external-sync rule)
    if (Stream *s { findStream(std::this_thread::get_id(), false) })
        drainGarbage(s->garbage);

    drainGarbage(m_anyGarbage);
}

UInt32 RVKDevice::findMemoryType(UInt32 typeBits, VkMemoryPropertyFlags props) const noexcept
{
    for (UInt32 i = 0; i < m_memoryProperties.memoryTypeCount; i++)
    {
        if ((typeBits & (1u << i)) &&
            (m_memoryProperties.memoryTypes[i].propertyFlags & props) == props)
            return i;
    }
    return UINT32_MAX;
}

// Records with @p record and submits (after the queued waits). The command buffer, fence and
// owned waits in @p out, VK_NULL_HANDLE cmd on failure (everything released). Takes the queue lock
// (the shared command pool and the queue need external synchronization), never while waiting.
struct ImmediateSubmission { VkCommandBuffer cmd { VK_NULL_HANDLE }; VkFence fence { VK_NULL_HANDLE }; std::vector<VkSemaphore> ownedWaits; };

static bool RecordAndSubmit(VkDevice device, VkQueue queue, VkCommandPool pool,
                            std::vector<std::pair<VkSemaphore, bool>> &pendingWaits,
                            const std::function<void(VkCommandBuffer)> &record, ImmediateSubmission &out) noexcept
{
    VkCommandBufferAllocateInfo allocInfo {};
    allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocInfo.commandPool = pool;
    allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocInfo.commandBufferCount = 1;

    if (vkAllocateCommandBuffers(device, &allocInfo, &out.cmd) != VK_SUCCESS)
    {
        out.cmd = VK_NULL_HANDLE;
        return false;
    }

    // Consume any semaphores queued via queueWait() so this submission waits on them.
    std::vector<VkSemaphore> waitSems;
    std::vector<VkPipelineStageFlags> waitStages;

    for (auto &pw : pendingWaits)
    {
        waitSems.push_back(pw.first);
        waitStages.push_back(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        if (pw.second)
            out.ownedWaits.push_back(pw.first);
    }

    pendingWaits.clear();

    VkCommandBufferBeginInfo beginInfo {};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VkFenceCreateInfo fenceInfo {};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;

    bool ok { vkBeginCommandBuffer(out.cmd, &beginInfo) == VK_SUCCESS };

    if (ok)
    {
        record(out.cmd);
        ok = vkEndCommandBuffer(out.cmd) == VK_SUCCESS && vkCreateFence(device, &fenceInfo, nullptr, &out.fence) == VK_SUCCESS;
    }

    if (ok)
    {
        VkSubmitInfo submit {};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.waitSemaphoreCount = waitSems.size();
        submit.pWaitSemaphores = waitSems.data();
        submit.pWaitDstStageMask = waitStages.data();
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &out.cmd;
        ok = vkQueueSubmit(queue, 1, &submit, out.fence) == VK_SUCCESS;
    }

    if (!ok)
    {
        if (out.fence != VK_NULL_HANDLE)
            vkDestroyFence(device, out.fence, nullptr);
        vkFreeCommandBuffers(device, pool, 1, &out.cmd);
        for (VkSemaphore s : out.ownedWaits)
            vkDestroySemaphore(device, s, nullptr);
        out = {};
    }

    return ok;
}

bool RVKDevice::immediateSubmit(const std::function<void(VkCommandBuffer)> &record) const noexcept
{
    ImmediateSubmission sub;

    {
        sendOwnStream();
        std::lock_guard<std::mutex> lock { m_queueMutex };
        flushBatchLocked();

        if (!RecordAndSubmit(m_device, m_graphicsQueue, m_commandPool, m_pendingWaits, record, sub))
            return false;
    }

    // Not holding the queue lock: other threads keep submitting meanwhile
    vkWaitForFences(m_device, 1, &sub.fence, VK_TRUE, UINT64_MAX);
    vkDestroyFence(m_device, sub.fence, nullptr);

    {
        std::lock_guard<std::mutex> lock { m_queueMutex };
        vkFreeCommandBuffers(m_device, m_commandPool, 1, &sub.cmd);
    }

    for (VkSemaphore s : sub.ownedWaits)
        vkDestroySemaphore(m_device, s, nullptr);

    return true;
}

bool RVKDevice::immediateSubmitAsync(const std::function<void(VkCommandBuffer)> &record, std::function<void()> done) const noexcept
{
    ImmediateSubmission sub;

    {
        sendOwnStream();
        std::lock_guard<std::mutex> lock { m_queueMutex };
        flushBatchLocked();

        if (!RecordAndSubmit(m_device, m_graphicsQueue, m_commandPool, m_pendingWaits, record, sub))
            return false;
    }

    // Released once the GPU is done, from any thread's clearGarbage() (the fence is destroyed there)
    deferDestroy(sub.fence, [this, cmd = sub.cmd, ownedWaits = std::move(sub.ownedWaits), done = std::move(done)]{
        {
            std::lock_guard<std::mutex> lock { m_queueMutex };
            vkFreeCommandBuffers(m_device, m_commandPool, 1, &cmd);
        }

        for (VkSemaphore s : ownedWaits)
            vkDestroySemaphore(m_device, s, nullptr);

        if (done)
            done();
    }, true);

    return true;
}

bool RVKDevice::submitCommand(VkCommandBuffer cmd) const noexcept
{
    sendOwnStream();
    std::lock_guard<std::mutex> lock { m_queueMutex };
    flushBatchLocked();

    std::vector<VkSemaphore> waitSems;
    std::vector<VkPipelineStageFlags> waitStages;
    std::vector<VkSemaphore> ownedWaits;
    for (auto &pw : m_pendingWaits)
    {
        waitSems.push_back(pw.first);
        waitStages.push_back(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        if (pw.second)
            ownedWaits.push_back(pw.first);
    }
    m_pendingWaits.clear();

    VkFence fence { VK_NULL_HANDLE };
    VkFenceCreateInfo fi {};
    fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (vkCreateFence(m_device, &fi, nullptr, &fence) != VK_SUCCESS)
        return false;

    VkSubmitInfo submit {};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.waitSemaphoreCount = waitSems.size();
    submit.pWaitSemaphores = waitSems.data();
    submit.pWaitDstStageMask = waitStages.data();
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cmd;

    bool ok { vkQueueSubmit(m_graphicsQueue, 1, &submit, fence) == VK_SUCCESS };
    if (ok)
        vkWaitForFences(m_device, 1, &fence, VK_TRUE, UINT64_MAX);

    vkDestroyFence(m_device, fence, nullptr);
    for (VkSemaphore s : ownedWaits)
        vkDestroySemaphore(m_device, s, nullptr);
    return ok;
}

bool RVKDevice::submitCommandAsync(VkCommandBuffer cmd, VkFence fence, std::vector<VkSemaphore> &ownedWaitsOut,
                                   VkSemaphore signal) const noexcept
{
    sendOwnStream();
    std::lock_guard<std::mutex> lock { m_queueMutex };
    flushBatchLocked();

    std::vector<VkSemaphore> waitSems;
    std::vector<VkPipelineStageFlags> waitStages;
    for (auto &pw : m_pendingWaits)
    {
        waitSems.push_back(pw.first);
        waitStages.push_back(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        if (pw.second)
            ownedWaitsOut.push_back(pw.first); // caller destroys these once `fence` signals
    }
    m_pendingWaits.clear();

    VkSubmitInfo submit {};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.waitSemaphoreCount = waitSems.size();
    submit.pWaitSemaphores = waitSems.data();
    submit.pWaitDstStageMask = waitStages.data();
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cmd;
    submit.signalSemaphoreCount = (signal != VK_NULL_HANDLE) ? 1 : 0;
    submit.pSignalSemaphores = (signal != VK_NULL_HANDLE) ? &signal : nullptr;

    return vkQueueSubmit(m_graphicsQueue, 1, &submit, fence) == VK_SUCCESS;
}

static constexpr size_t MaxFreeCmdsPerThread { 16 }, MaxFreeVbos { 16 }, MaxFreeDescPools { 32 };

bool RVKDevice::takePassCmd(PassCmd &out) const noexcept
{
    std::lock_guard<std::mutex> lock { m_recycleMutex };
    auto it { m_freeCmds.find(std::this_thread::get_id()) };

    if (it == m_freeCmds.end() || it->second.empty())
        return false;

    out = it->second.back();
    it->second.pop_back();
    return true;
}

void RVKDevice::recyclePassCmd(const PassCmd &cmd) const noexcept
{
    if (cmd.pool == VK_NULL_HANDLE)
        return;

    // Its command buffer back to the initial state, kept allocated
    vkResetCommandPool(m_device, cmd.pool, 0);

    {
        std::lock_guard<std::mutex> lock { m_recycleMutex };
        auto &list { m_freeCmds[std::this_thread::get_id()] };

        if (list.size() < MaxFreeCmdsPerThread && cmd.cmd != VK_NULL_HANDLE)
        {
            list.push_back(cmd);
            return;
        }
    }

    vkDestroyCommandPool(m_device, cmd.pool, nullptr);
}

bool RVKDevice::takePassVbo(PassVbo &out) const noexcept
{
    std::lock_guard<std::mutex> lock { m_recycleMutex };

    if (m_freeVbos.empty())
        return false;

    out = m_freeVbos.back();
    m_freeVbos.pop_back();
    return true;
}

void RVKDevice::recyclePassVbo(const PassVbo &vbo) const noexcept
{
    if (vbo.buffer == VK_NULL_HANDLE)
        return;

    {
        std::lock_guard<std::mutex> lock { m_recycleMutex };

        if (m_freeVbos.size() < MaxFreeVbos && vbo.mapped)
        {
            m_freeVbos.push_back(vbo);
            return;
        }
    }

    if (vbo.mapped)
        vkUnmapMemory(m_device, vbo.memory);

    vkFreeMemory(m_device, vbo.memory, nullptr);
    vkDestroyBuffer(m_device, vbo.buffer, nullptr);
}

VkDescriptorPool RVKDevice::takeDescPool() const noexcept
{
    std::lock_guard<std::mutex> lock { m_recycleMutex };

    if (m_freeDescPools.empty())
        return VK_NULL_HANDLE;

    const VkDescriptorPool pool { m_freeDescPools.back() };
    m_freeDescPools.pop_back();
    return pool;
}

void RVKDevice::recycleDescPool(VkDescriptorPool pool) const noexcept
{
    if (pool == VK_NULL_HANDLE)
        return;

    vkResetDescriptorPool(m_device, pool, 0);

    {
        std::lock_guard<std::mutex> lock { m_recycleMutex };

        if (m_freeDescPools.size() < MaxFreeDescPools)
        {
            m_freeDescPools.push_back(pool);
            return;
        }
    }

    vkDestroyDescriptorPool(m_device, pool, nullptr);
}

void RVKDevice::deferDestroy(VkFence fence, std::function<void()> cleanup, bool anyThread) const noexcept
{
    // A default id: drained by any thread (see clearGarbage())
    pushGarbage({ std::make_shared<Fence>(m_device, fence), std::move(cleanup), anyThread ? std::thread::id {} : std::this_thread::get_id() });
}

std::mutex RVKDevice::s_skQueuesMutex;
std::vector<std::pair<VkQueue, const RVKDevice*>> RVKDevice::s_skQueues;

const RVKDevice *RVKDevice::DeviceOfQueue(VkQueue queue) noexcept
{
    std::lock_guard<std::mutex> lock { s_skQueuesMutex };
    for (const auto &[q, dev] : s_skQueues)
        if (q == queue)
            return dev;
    return nullptr;
}

VKAPI_ATTR VkResult VKAPI_CALL RVKDevice::SkQueueSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo *submits, VkFence fence)
{
    const RVKDevice *dev { DeviceOfQueue(queue) };

    if (!dev)
        return vkQueueSubmit(queue, count, submits, fence);

    dev->sendOwnStream();
    std::lock_guard<std::mutex> lock { dev->m_queueMutex };
    dev->flushBatchLocked();
    return vkQueueSubmit(queue, count, submits, fence);
}

VKAPI_ATTR VkResult VKAPI_CALL RVKDevice::SkQueueWaitIdle(VkQueue queue)
{
    const RVKDevice *dev { DeviceOfQueue(queue) };

    if (!dev)
        return vkQueueWaitIdle(queue);

    dev->sendOwnStream();
    std::lock_guard<std::mutex> lock { dev->m_queueMutex };
    dev->flushBatchLocked();
    return vkQueueWaitIdle(queue);
}

static thread_local bool t_skiaUsed { true };

void RVKDevice::MarkSkiaUsed() noexcept
{
    t_skiaUsed = true;
}

bool RVKDevice::TakeSkiaUsed() noexcept
{
    const bool used { t_skiaUsed };
    t_skiaUsed = false;
    return used;
}

RVKDevice::Stream *RVKDevice::findStream(std::thread::id thread, bool create) const noexcept
{
    // This thread's, looked up very often: cached (devices by id, an address may be reused)
    struct Cache { UInt64 device { 0 }; Stream *stream { nullptr }; };
    static thread_local Cache t_cache;
    const bool self { thread == std::this_thread::get_id() };

    if (self && t_cache.device == m_uid)
        return t_cache.stream;

    std::lock_guard<std::mutex> lock { m_streamsMutex };
    auto it { m_streams.find(thread) };

    if (it != m_streams.end())
    {
        if (self)
            t_cache = { m_uid, it->second.get() };
        return it->second.get();
    }

    if (!create)
        return nullptr;

    auto stream { std::make_unique<Stream>() };
    stream->owner = thread;
    auto *ret { stream.get() };
    m_streams.emplace(thread, std::move(stream));

    if (self)
        t_cache = { m_uid, ret };

    return ret;
}

VkCommandBuffer RVKDevice::beginStream() const noexcept
{
    Stream *s { findStream(std::this_thread::get_id(), true) };
    s->mutex.lock();

    if (s->cmd.pool == VK_NULL_HANDLE)
    {
        // A recycled command pool and buffer of this thread, else new ones
        PassCmd cmd {};

        if (!takePassCmd(cmd))
        {
            VkCommandPoolCreateInfo pci {};
            pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
            pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT | VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
            pci.queueFamilyIndex = m_graphicsQueueFamily;

            if (vkCreateCommandPool(m_device, &pci, nullptr, &cmd.pool) != VK_SUCCESS)
            {
                s->mutex.unlock();
                return VK_NULL_HANDLE;
            }

            VkCommandBufferAllocateInfo cai {};
            cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
            cai.commandPool = cmd.pool;
            cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            cai.commandBufferCount = 1;

            if (vkAllocateCommandBuffers(m_device, &cai, &cmd.cmd) != VK_SUCCESS)
            {
                vkDestroyCommandPool(m_device, cmd.pool, nullptr);
                s->mutex.unlock();
                return VK_NULL_HANDLE;
            }
        }

        VkCommandBufferBeginInfo cbi {};
        cbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        cbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cmd.cmd, &cbi);
        s->cmd = cmd;
    }

    s->recording = true;
    return s->cmd.cmd;
}

void RVKDevice::endStream(std::function<void()> cleanup) const noexcept
{
    Stream *s { findStream(std::this_thread::get_id(), false) };

    if (!s || !s->recording)
        return;

    if (cleanup)
        s->cleanups.emplace_back(std::move(cleanup));

    s->recording = false;

    // Another thread needs a sync made while it was open (see resolvePoint())
    if (s->sendRequested.exchange(false))
        sendStreamLocked(*s);

    s->mutex.unlock();
}

void RVKDevice::sendOwnStream() const noexcept
{
    Stream *s { findStream(std::this_thread::get_id(), false) };

    if (!s)
        return;

    // Its waits go with this thread's next submission (e.g. a copy of the client buffer waited for)
    bool waits;
    {
        std::lock_guard<std::mutex> lock { s->waitsMutex };
        waits = !s->waits.empty(); // Only this thread adds them
    }

    if (waits)
    {
        std::lock_guard<std::mutex> lock { m_queueMutex };
        handOverWaitsLocked(*s);
    }

    // Recording a pass: it can't be ended yet (sent later, when the thread is done)
    if (s->recording)
        return;

    std::lock_guard<std::mutex> lock { s->mutex };
    sendStreamLocked(*s);
}

void RVKDevice::sendStreamLocked(Stream &s) const noexcept
{
    if (s.cmd.pool == VK_NULL_HANDLE)
        return;

    vkEndCommandBuffer(s.cmd.cmd);

    {
        std::lock_guard<std::mutex> lock { m_queueMutex };

        if (m_batchCmds.empty())
            m_batchSince = std::chrono::steady_clock::now();

        m_batchCmds.push_back(s.cmd.cmd);
        handOverWaitsLocked(s); // In the same submission

        // Per-pass resources, then the command buffer: back to its thread once the GPU is done
        for (auto &cleanup : s.cleanups)
            m_batchEntries.push_back({ std::move(cleanup), s.owner });

        m_batchEntries.push_back({ [this, cmd = s.cmd] { recyclePassCmd(cmd); }, s.owner });

        // Points are assigned in submission order (a timeline only moves forward)
        if (s.point)
        {
            s.point->value.store(++m_syncPoint, std::memory_order_release);
            m_batchSignalsSync = true;
        }
    }

    s.cmd = {};
    s.cleanups.clear();

    if (s.point)
    {
        s.point.reset();
        std::lock_guard<std::mutex> lock { m_streamSentMutex };
        m_streamSent.notify_all();
    }
}

UInt64 RVKDevice::resolvePoint(const std::shared_ptr<SyncPoint> &point, std::thread::id owner) const noexcept
{
    if (!point)
        return 0;

    if (const UInt64 value { point->value.load(std::memory_order_acquire) })
        return value;

    Stream *s { findStream(owner, false) };

    if (!s)
        return 0;

    if (owner == std::this_thread::get_id())
    {
        sendOwnStream();
        return point->value.load(std::memory_order_acquire);
    }

    // Queued by whoever gets the stream first: here if its thread isn't recording a pass, else
    // by its thread once the pass ends (bounded, in case it waits for something held here)
    const auto deadline { std::chrono::steady_clock::now() + std::chrono::seconds(1) };

    while (true)
    {
        {
            std::unique_lock<std::mutex> lock { s->mutex, std::try_to_lock };

            if (lock.owns_lock())
            {
                if (!point->value.load(std::memory_order_acquire))
                    sendStreamLocked(*s);
                break;
            }
        }

        s->sendRequested = true;

        std::unique_lock<std::mutex> lock { m_streamSentMutex };
        m_streamSent.wait_for(lock, std::chrono::milliseconds(5), [&] { return point->value.load(std::memory_order_acquire) != 0; });

        if (point->value.load(std::memory_order_acquire) || std::chrono::steady_clock::now() >= deadline)
            break;
    }

    const UInt64 value { point->value.load(std::memory_order_acquire) };

    if (!value)
        RLog(CZWarning, CZLN, "A sync of another thread could not be submitted in time, its work may be unordered");

    return value;
}

bool RVKDevice::enqueueCommand(VkCommandBuffer cmd, std::function<void()> cleanup, VkSemaphore signal) const noexcept
{
    sendOwnStream(); // Recorded before
    std::lock_guard<std::mutex> lock { m_queueMutex };

    if (m_batchCmds.empty())
        m_batchSince = std::chrono::steady_clock::now();

    m_batchCmds.push_back(cmd);
    m_batchEntries.push_back({ std::move(cleanup), std::this_thread::get_id() });
    return signal == VK_NULL_HANDLE || flushBatchLocked(signal);
}

void RVKDevice::flushBatch() const noexcept
{
    sendOwnStream();
    std::lock_guard<std::mutex> lock { m_queueMutex };
    flushBatchLocked();
}

void RVKDevice::flushStaleBatch() const noexcept
{
    sendOwnStream(); // Once per frame or main loop iteration at least
    std::lock_guard<std::mutex> lock { m_queueMutex };

    if (!m_batchCmds.empty() && std::chrono::steady_clock::now() - m_batchSince >= std::chrono::milliseconds(32))
        flushBatchLocked();
}

bool RVKDevice::flushBatchLocked(VkSemaphore signal) const noexcept
{
    if (m_batchCmds.empty() && !m_batchSignalsSync && signal == VK_NULL_HANDLE)
        return true;

    // One fence for the whole batch, shared by its garbage entries
    VkFence fence { VK_NULL_HANDLE };
    VkFenceCreateInfo fi {};
    fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (vkCreateFence(m_device, &fi, nullptr, &fence) != VK_SUCCESS)
        fence = VK_NULL_HANDLE;

    // Waits queued by RVKSync::gpuWait() since the last submission. Applied to the whole batch:
    // their signals were submitted before them (an export sends the batch first), so the earlier
    // commands are only delayed, never deadlocked.
    std::vector<VkSemaphore> waitSems, ownedWaits, signals;
    std::vector<VkPipelineStageFlags> waitStages;
    std::vector<UInt64> waitValues, signalValues;

    for (auto &pw : m_pendingWaits)
    {
        waitSems.push_back(pw.first);
        waitStages.push_back(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        waitValues.push_back(0); // Binary
        if (pw.second)
            ownedWaits.push_back(pw.first);
    }
    m_pendingWaits.clear();

    if (signal != VK_NULL_HANDLE)
    {
        signals.push_back(signal);
        signalValues.push_back(0); // Binary
    }

    const bool timeline { m_batchSignalsSync };

    if (m_batchSignalsSync)
    {
        signals.push_back(m_syncSemaphore);
        signalValues.push_back(m_syncPoint); // The latest point covers the earlier ones
        m_batchSignalsSync = false;
    }

    VkTimelineSemaphoreSubmitInfo tsi {};
    tsi.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
    tsi.waitSemaphoreValueCount = waitValues.size();
    tsi.pWaitSemaphoreValues = waitValues.data();
    tsi.signalSemaphoreValueCount = signalValues.size();
    tsi.pSignalSemaphoreValues = signalValues.data();

    VkSubmitInfo submit {};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.pNext = timeline ? &tsi : nullptr;
    submit.waitSemaphoreCount = waitSems.size();
    submit.pWaitSemaphores = waitSems.data();
    submit.pWaitDstStageMask = waitStages.data();
    submit.commandBufferCount = m_batchCmds.size();
    submit.pCommandBuffers = m_batchCmds.data();
    submit.signalSemaphoreCount = signals.size();
    submit.pSignalSemaphores = signals.data();

    const bool ok { vkQueueSubmit(m_graphicsQueue, 1, &submit, fence) == VK_SUCCESS };

    if (!ok || fence == VK_NULL_HANDLE)
    {
        // Nothing left to track: free everything once the queue is idle
        vkQueueWaitIdle(m_graphicsQueue);
        if (fence != VK_NULL_HANDLE)
            vkDestroyFence(m_device, fence, nullptr);
        fence = VK_NULL_HANDLE;
    }

    m_batchCmds.clear();
    auto batchFence { std::make_shared<Fence>(m_device, fence) };

    for (auto &e : m_batchEntries)
        pushGarbage({ batchFence, std::move(e.cleanup), e.owner });

    if (!ownedWaits.empty())
        pushGarbage({ batchFence, [this, ow = std::move(ownedWaits)] {
            for (VkSemaphore s : ow) vkDestroySemaphore(m_device, s, nullptr);
        }, std::thread::id {} });

    m_batchEntries.clear();
    return ok;
}

void RVKDevice::destroyWhenIdle(std::function<void()> cleanup) noexcept
{
    if (m_device == VK_NULL_HANDLE)
        return;

    VkFence fence { VK_NULL_HANDLE };
    VkFenceCreateInfo fi {};
    fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;

    if (vkCreateFence(m_device, &fi, nullptr, &fence) == VK_SUCCESS && submitSignal(VK_NULL_HANDLE, fence))
    {
        deferDestroy(fence, std::move(cleanup), true);
        return;
    }

    if (fence != VK_NULL_HANDLE)
        vkDestroyFence(m_device, fence, nullptr);

    wait();
    cleanup();
}

UInt64 RVKDevice::queueWait(VkSemaphore semaphore, bool owned) const noexcept
{
    // Kept with this thread's work: another thread's submission must not take it
    Stream *s { findStream(std::this_thread::get_id(), true) };
    std::lock_guard<std::mutex> lock { s->waitsMutex };
    if (semaphore != VK_NULL_HANDLE)
        s->waits.emplace_back(semaphore, owned);
    return s->waitsSerial;
}

UInt64 RVKDevice::waitsSerial() const noexcept
{
    Stream *s { findStream(std::this_thread::get_id(), true) };
    std::lock_guard<std::mutex> lock { s->waitsMutex };
    return s->waitsSerial;
}

void RVKDevice::handOverWaitsLocked(Stream &s) const noexcept
{
    std::lock_guard<std::mutex> lock { s.waitsMutex };

    if (s.waits.empty())
        return;

    m_pendingWaits.insert(m_pendingWaits.end(), s.waits.begin(), s.waits.end());
    s.waits.clear();
    s.waitsSerial++;
}

bool RVKDevice::submitSignal(VkSemaphore semaphore, VkFence fence) const noexcept
{
    sendOwnStream();
    std::lock_guard<std::mutex> lock { m_queueMutex };
    flushBatchLocked();

    VkSubmitInfo submit {};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    // A null semaphore yields a fence-only signal (CPU-side completion tracking).
    submit.signalSemaphoreCount = semaphore != VK_NULL_HANDLE ? 1 : 0;
    submit.pSignalSemaphores = semaphore != VK_NULL_HANDLE ? &semaphore : nullptr;

    return vkQueueSubmit(m_graphicsQueue, 1, &submit, fence) == VK_SUCCESS;
}

bool RVKDevice::submitSignalTimeline(VkSemaphore semaphore, UInt64 value, VkFence fence) const noexcept
{
    sendOwnStream();
    std::lock_guard<std::mutex> lock { m_queueMutex };
    flushBatchLocked();

    VkTimelineSemaphoreSubmitInfo tsi {};
    tsi.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
    tsi.signalSemaphoreValueCount = 1;
    tsi.pSignalSemaphoreValues = &value;

    VkSubmitInfo submit {};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.pNext = &tsi;
    submit.signalSemaphoreCount = 1;
    submit.pSignalSemaphores = &semaphore;

    return vkQueueSubmit(m_graphicsQueue, 1, &submit, fence) == VK_SUCCESS;
}

bool RVKDevice::init() noexcept
{
    return initPropsAndFeatures() &&
           initExtensions() &&
           initDRM() &&
           initQueues() &&
           initDevice() &&
           initProcs() &&
           initSkia() &&
           initFormats();
}

bool RVKDevice::initPropsAndFeatures() noexcept
{
    vkGetPhysicalDeviceProperties(physicalDevice(), &m_properties);
    vkGetPhysicalDeviceFeatures(physicalDevice(), &m_features);
    vkGetPhysicalDeviceMemoryProperties(physicalDevice(), &m_memoryProperties);

    if (m_properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU)
    {
        // CPU devices (e.g. llvmpipe/lavapipe) are skipped by default; opt in for a software
        // Vulkan fallback (and to exercise multi-device / cross-device paths).
        const char *allowCpu { std::getenv("CZ_REAM_VK_ALLOW_CPU") };
        if (!allowCpu || atoi(allowCpu) == 0)
        {
            RLog(CZWarning, CZLN, "{}: Unsupported Vulkan device type (CPU). Ignoring it...", m_properties.deviceName);
            return false;
        }
    }

    // Ream's painter uses only vertex/fragment stages; a geometry shader is not required.

    // Score: prefer discrete > integrated > virtual.
    switch (m_properties.deviceType)
    {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:   m_score = 400; break;
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: m_score = 300; break;
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:    m_score = 200; break;
    default:                                     m_score = 100; break;
    }

    return true;
}

bool RVKDevice::initExtensions() noexcept
{
    UInt32 count { 0 };

    if (vkEnumerateDeviceExtensionProperties(physicalDevice(), nullptr, &count, nullptr) != VK_SUCCESS)
    {
        RLog(CZError, CZLN, "{}: Failed to retrieve device extension count", m_properties.deviceName);
        return false;
    }

    m_extensions.resize(count);

    if (vkEnumerateDeviceExtensionProperties(physicalDevice(), nullptr, &count, m_extensions.data()) != VK_SUCCESS)
    {
        RLog(CZError, CZLN, "{}: Failed to retrieve device extensions", m_properties.deviceName);
        return false;
    }

    auto enable = [this](const char *ext) -> bool
    {
        if (!hasExtension(ext))
            return false;
        m_requiredExtensions.emplace_back(ext);
        return true;
    };

    // The DRM platform must be able to associate the physical device with a DRM node.
    if (m_core.platform() == RPlatform::DRM && !hasExtension(VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME))
    {
        RLog(CZError, CZLN, "{}: Missing required device extension {}", m_properties.deviceName, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME);
        return false;
    }
    m_ext.EXT_physical_device_drm = hasExtension(VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME);

    if (m_core.platform() == RPlatform::Wayland)
        m_ext.KHR_swapchain = enable(VK_KHR_SWAPCHAIN_EXTENSION_NAME);

    // DMA-buf import/export + DRM format modifier images (the compositor path).
    {
        const bool extMem   { enable(VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME) };
        const bool extMemFd { enable(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) };
        m_ext.KHR_external_memory_fd      = extMem && extMemFd;
        m_ext.EXT_external_memory_dma_buf = m_ext.KHR_external_memory_fd && enable(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
    }
    m_ext.KHR_image_format_list         = enable(VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME);
    m_ext.EXT_image_drm_format_modifier = enable(VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
    m_ext.EXT_queue_family_foreign      = enable(VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME);

    // Synchronization / interop.
    m_ext.KHR_timeline_semaphore = enable(VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME);
    m_ext.KHR_synchronization2   = enable(VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME);
    {
        const bool extSem   { enable(VK_KHR_EXTERNAL_SEMAPHORE_EXTENSION_NAME) };
        const bool extSemFd { enable(VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME) };
        m_ext.KHR_external_semaphore_fd = extSem && extSemFd;
    }

    // VK_KHR_dynamic_rendering pulls a dependency chain (depth_stencil_resolve,
    // create_renderpass2, multiview, maintenance2). The painter uses VkRenderPass instead,
    // so it is intentionally not enabled here (revisit in Phase 5 if desired).
    m_ext.KHR_dynamic_rendering = false;

    return true;
}

bool RVKDevice::initDRM() noexcept
{
    if (!m_ext.EXT_physical_device_drm)
        goto end;

    {
        VkPhysicalDeviceProperties2 props2 {};
        props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;

        VkPhysicalDeviceDrmPropertiesEXT drmProps {};
        drmProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT;

        drmProps.pNext = props2.pNext;
        props2.pNext = &drmProps;

        vkGetPhysicalDeviceProperties2(m_physicalDevice, &props2);

        if (m_core.platform() == RPlatform::Wayland)
        {
            // The GBM allocator is best-effort on Wayland; DMA interop still works without it.
            const auto renderDev { makedev(drmProps.renderMajor, drmProps.renderMinor) };
            const auto primaryDev { makedev(drmProps.primaryMajor, drmProps.primaryMinor) };
            const dev_t chosen { drmProps.hasRender ? renderDev : primaryDev };

            drmDevicePtr device;
            if (drmGetDeviceFromDevId(chosen, 0, &device) == 0)
            {
                const int nodeType { drmProps.hasRender ? DRM_NODE_RENDER : DRM_NODE_PRIMARY };
                if (device->available_nodes & (1 << nodeType) && device->nodes[nodeType])
                {
                    m_drmNode = device->nodes[nodeType];
                    m_drmFd = open(m_drmNode.c_str(), O_RDWR | O_CLOEXEC | O_NONBLOCK);
                    if (m_drmFd >= 0)
                    {
                        m_id = chosen;
                        setDRMDriverName(m_drmFd);
                        m_gbmDevice = gbm_create_device(m_drmFd);
                        log = RLog.newWithContext(CZStringUtils::SubStrAfterLastOf(m_drmNode, "/"));
                    }
                }
                drmFreeDevice(&device);
            }
            return true;
        }
        else
        {
            const auto primaryDev { makedev(drmProps.primaryMajor, drmProps.primaryMinor) };
            const auto renderDev { makedev(drmProps.renderMajor, drmProps.renderMinor) };

            for (auto handle : m_core.options().platformHandle->asDRM()->fds())
            {
                struct stat devStat { };

                if (fstat(handle.fd, &devStat) != 0)
                    continue;

                if (devStat.st_rdev == primaryDev || devStat.st_rdev == renderDev)
                {
                    m_id = devStat.st_rdev;
                    m_drmFd = handle.fd;
                    m_drmUserData = handle.userData;

                    drmDevicePtr device;

                    if (drmGetDevice(m_drmFd, &device) == 0)
                    {
                        if (device->available_nodes & (1 << DRM_NODE_PRIMARY) && device->nodes[DRM_NODE_PRIMARY])
                            m_drmNode = device->nodes[DRM_NODE_PRIMARY];
                        else if (device->available_nodes & (1 << DRM_NODE_RENDER) && device->nodes[DRM_NODE_RENDER])
                            m_drmNode = device->nodes[DRM_NODE_RENDER];

                        drmFreeDevice(&device);
                    }

                    if (m_drmNode.empty())
                        m_drmNode = "Unknown Device";
                    else
                    {
                        // For DRM leases, only with the primary node (DRM master): opening it from a
                        // render node (headless processes, e.g. the asset broker) would make this
                        // process DRM master if nobody is, and the compositor then can't take the GPU
                        if (drmGetNodeTypeFromFd(m_drmFd) == DRM_NODE_PRIMARY)
                            m_drmFdReadOnly = open(m_drmNode.c_str(), O_RDONLY | O_CLOEXEC);
                        log = RLog.newWithContext(CZStringUtils::SubStrAfterLastOf(m_drmNode, "/"));
                    }

                    setDRMDriverName(m_drmFd);

                    m_gbmDevice = gbm_create_device(m_drmFd);
                    if (!m_gbmDevice)
                        RLog(CZWarning, CZLN, "{}: Failed to create gbm_device", m_properties.deviceName);

                    UInt64 value {};
                    drmGetCap(m_drmFd, DRM_CAP_ADDFB2_MODIFIERS, &value);
                    m_caps.AddFb2Modifiers = value == 1;
                    value = 0;
                    drmGetCap(m_drmFd, DRM_CAP_DUMB_BUFFER, &value);
                    m_caps.DumbBuffer = value == 1;

                    return true;
                }
            }

            RLog(CZError, CZLN, "{}: Failed to associate device with a DRM node. Ignoring it...", m_properties.deviceName);
        }
    }

end:
    if (m_core.platform() == RPlatform::Wayland)
        return true;

    // Mandatory for the DRM platform
    return false;
}

bool RVKDevice::initQueues() noexcept
{
    UInt32 count { 0 };
    vkGetPhysicalDeviceQueueFamilyProperties(m_physicalDevice, &count, nullptr);

    std::vector<VkQueueFamilyProperties> families { count };
    vkGetPhysicalDeviceQueueFamilyProperties(m_physicalDevice, &count, families.data());

    for (UInt32 i = 0; i < count; i++)
    {
        if (families[i].queueCount > 0 && (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT))
        {
            m_graphicsQueueFamily = i;
            return true;
        }
    }

    RLog(CZError, CZLN, "{}: No graphics-capable queue family found", m_properties.deviceName);
    return false;
}

bool RVKDevice::initDevice() noexcept
{
    const float priority { 1.f };

    VkDeviceQueueCreateInfo queueInfo {};
    queueInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queueInfo.queueFamilyIndex = m_graphicsQueueFamily;
    queueInfo.queueCount = 1;
    queueInfo.pQueuePriorities = &priority;

    // Build a VkPhysicalDeviceFeatures2 chain and enable only the supported extension features.
    m_features2 = {};
    m_features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;

    void **next { &m_features2.pNext };

    if (m_ext.KHR_timeline_semaphore)
    {
        m_timelineFeatures = {};
        m_timelineFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES;
        *next = &m_timelineFeatures;
        next = &m_timelineFeatures.pNext;
    }

    if (m_ext.KHR_synchronization2)
    {
        m_sync2Features = {};
        m_sync2Features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES;
        *next = &m_sync2Features;
        next = &m_sync2Features.pNext;
    }

    if (m_ext.KHR_dynamic_rendering)
    {
        m_dynRenderFeatures = {};
        m_dynRenderFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES;
        *next = &m_dynRenderFeatures;
        next = &m_dynRenderFeatures.pNext;
    }

    // Probe which of the chained features are actually supported (fills the *Features structs),
    // and capture the supported core features to enable.
    vkGetPhysicalDeviceFeatures2(m_physicalDevice, &m_features2);

    // Disable feature flags we don't need but keep the ones required by the backend.
    if (m_ext.KHR_timeline_semaphore && !m_timelineFeatures.timelineSemaphore)
        m_ext.KHR_timeline_semaphore = false;
    if (m_ext.KHR_synchronization2 && !m_sync2Features.synchronization2)
        m_ext.KHR_synchronization2 = false;
    if (m_ext.KHR_dynamic_rendering && !m_dynRenderFeatures.dynamicRendering)
        m_ext.KHR_dynamic_rendering = false;

    VkDeviceCreateInfo createInfo {};
    createInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    createInfo.pNext = &m_features2; // features2 in pNext => pEnabledFeatures must be null
    createInfo.queueCreateInfoCount = 1;
    createInfo.pQueueCreateInfos = &queueInfo;
    createInfo.enabledExtensionCount = m_requiredExtensions.size();
    createInfo.ppEnabledExtensionNames = m_requiredExtensions.data();

    if (vkCreateDevice(m_physicalDevice, &createInfo, nullptr, &m_device) != VK_SUCCESS)
    {
        RLog(CZError, CZLN, "{}: Failed to create VkDevice", m_properties.deviceName);
        return false;
    }

    vkGetDeviceQueue(m_device, m_graphicsQueueFamily, 0, &m_graphicsQueue);

    VkCommandPoolCreateInfo poolInfo {};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT | VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    poolInfo.queueFamilyIndex = m_graphicsQueueFamily;

    if (vkCreateCommandPool(m_device, &poolInfo, nullptr, &m_commandPool) != VK_SUCCESS)
    {
        RLog(CZError, CZLN, "{}: Failed to create command pool", m_properties.deviceName);
        return false;
    }

    // Capabilities that depend on the created device.
    m_caps.Rendering = true;
    m_caps.SyncCPU = true;
    m_caps.SyncGPU = true;

    if (m_ext.KHR_timeline_semaphore && drmFd() >= 0)
    {
        UInt64 soCap { 0 }, tlCap { 0 };
        drmGetCap(drmFd(), DRM_CAP_SYNCOBJ, &soCap);
        drmGetCap(drmFd(), DRM_CAP_SYNCOBJ_TIMELINE, &tlCap);
        m_caps.Timeline = soCap == 1 && tlCap == 1;
    }
    else
        m_caps.Timeline = m_ext.KHR_timeline_semaphore;

    // Query ACTUAL sync_file (SYNC_FD) support rather than assuming the extension implies it: NVIDIA
    // advertises VK_KHR_external_semaphore_fd (OPAQUE_FD) but does NOT support SYNC_FD. Getting this
    // wrong is what silently broke synchronization on NVIDIA.
    bool syncFdExport { false }, syncFdImport { false };
    if (m_ext.KHR_external_semaphore_fd)
    {
        VkPhysicalDeviceExternalSemaphoreInfo info {};
        info.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO;
        info.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        VkExternalSemaphoreProperties props {};
        props.sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES;
        vkGetPhysicalDeviceExternalSemaphoreProperties(m_physicalDevice, &info, &props);
        syncFdExport = props.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT;
        syncFdImport = props.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT;
    }

    // Export: producing a sync_file works either via SYNC_FD or via a drm_syncobj timeline point.
    m_caps.SyncExport = syncFdExport || m_caps.Timeline;
    // Import: a GPU-side wait on an external sync_file needs SYNC_FD import (importing a drm_syncobj
    // into a VK semaphore is rejected by NVIDIA). Without it, cross-device waits fall back to CPU.
    m_caps.SyncImport = syncFdImport;

    RLog(CZTrace, CZLN, "{}: VkDevice created", m_properties.deviceName);
    return true;
}

bool RVKDevice::initProcs() noexcept
{
    auto load = [this](const char *name) -> PFN_vkVoidFunction
    {
        return vkGetDeviceProcAddr(m_device, name);
    };

    if (m_ext.KHR_external_memory_fd)
    {
        m_procs.getMemoryFdKHR = (PFN_vkGetMemoryFdKHR) load("vkGetMemoryFdKHR");
        m_procs.getMemoryFdPropertiesKHR = (PFN_vkGetMemoryFdPropertiesKHR) load("vkGetMemoryFdPropertiesKHR");
    }

    if (m_ext.EXT_image_drm_format_modifier)
        m_procs.getImageDrmFormatModifierPropertiesEXT = (PFN_vkGetImageDrmFormatModifierPropertiesEXT) load("vkGetImageDrmFormatModifierPropertiesEXT");

    if (m_ext.KHR_external_semaphore_fd)
    {
        m_procs.importSemaphoreFdKHR = (PFN_vkImportSemaphoreFdKHR) load("vkImportSemaphoreFdKHR");
        m_procs.getSemaphoreFdKHR = (PFN_vkGetSemaphoreFdKHR) load("vkGetSemaphoreFdKHR");
    }

    if (m_ext.KHR_timeline_semaphore)
    {
        m_procs.getSemaphoreCounterValueKHR = (PFN_vkGetSemaphoreCounterValueKHR) load("vkGetSemaphoreCounterValueKHR");
        m_procs.waitSemaphoresKHR = (PFN_vkWaitSemaphoresKHR) load("vkWaitSemaphoresKHR");
        m_procs.signalSemaphoreKHR = (PFN_vkSignalSemaphoreKHR) load("vkSignalSemaphoreKHR");
    }

    if (m_ext.KHR_synchronization2)
    {
        m_procs.queueSubmit2KHR = (PFN_vkQueueSubmit2KHR) load("vkQueueSubmit2KHR");
        m_procs.cmdPipelineBarrier2KHR = (PFN_vkCmdPipelineBarrier2KHR) load("vkCmdPipelineBarrier2KHR");
    }

    if (m_ext.KHR_dynamic_rendering)
    {
        m_procs.cmdBeginRenderingKHR = (PFN_vkCmdBeginRenderingKHR) load("vkCmdBeginRenderingKHR");
        m_procs.cmdEndRenderingKHR = (PFN_vkCmdEndRenderingKHR) load("vkCmdEndRenderingKHR");
    }

    return true;
}

bool RVKDevice::initSkia() noexcept
{
    const VkInstance instance { core().instance() };

    {
        std::lock_guard<std::mutex> lock { s_skQueuesMutex };
        s_skQueues.emplace_back(m_graphicsQueue, this);
    }

    m_getProc = [](const char *name, VkInstance i, VkDevice d) -> PFN_vkVoidFunction
    {
        // Skia's queue submissions go through the device: after Ream's pending batch (queue
        // order = recording order) and under the queue lock (external synchronization)
        if (strcmp(name, "vkQueueSubmit") == 0)
            return reinterpret_cast<PFN_vkVoidFunction>(SkQueueSubmit);
        if (strcmp(name, "vkQueueWaitIdle") == 0)
            return reinterpret_cast<PFN_vkVoidFunction>(SkQueueWaitIdle);

        if (d != VK_NULL_HANDLE)
            return vkGetDeviceProcAddr(d, name);
        return vkGetInstanceProcAddr(i, name);
    };

    const auto &instExts { core().enabledInstanceExtensions() };
    m_skExtensions.init(m_getProc, instance, m_physicalDevice,
                        instExts.size(), instExts.data(),
                        m_requiredExtensions.size(), m_requiredExtensions.data());

    skgpu::VulkanBackendContext bc {};
    bc.fInstance = instance;
    bc.fPhysicalDevice = m_physicalDevice;
    bc.fDevice = m_device;
    bc.fQueue = m_graphicsQueue;
    bc.fGraphicsQueueIndex = m_graphicsQueueFamily;
    bc.fMaxAPIVersion = VK_API_VERSION_1_1;
    bc.fVkExtensions = &m_skExtensions;
    bc.fDeviceFeatures2 = &m_features2;
    bc.fGetProc = m_getProc;

    m_allocator = skgpu::VulkanMemoryAllocators::Make(bc, skgpu::ThreadSafe::kYes, std::nullopt);

    if (!m_allocator)
    {
        RLog(CZError, CZLN, "{}: Failed to create Vulkan memory allocator", m_properties.deviceName);
        return false;
    }

    // The Skia GrDirectContext is created lazily on first use (skContext()). This avoids paying
    // for it on devices used only for the native painter / DMA transfers, and avoids initializing
    // Skia's Vulkan caps on devices where that is problematic (e.g. some software implementations).
    return true;
}

sk_sp<GrDirectContext> RVKDevice::makeSkContext() const noexcept
{
    skgpu::VulkanBackendContext bc {};
    bc.fInstance = core().instance();
    bc.fPhysicalDevice = m_physicalDevice;
    bc.fDevice = m_device;
    bc.fQueue = m_graphicsQueue;
    bc.fGraphicsQueueIndex = m_graphicsQueueFamily;
    bc.fMaxAPIVersion = VK_API_VERSION_1_1;
    bc.fVkExtensions = &m_skExtensions;
    bc.fDeviceFeatures2 = &m_features2;
    bc.fMemoryAllocator = m_allocator;
    bc.fGetProc = m_getProc;

    return GrDirectContexts::MakeVulkan(bc, CZ::GetSKContextOptions());
}

sk_sp<GrDirectContext> RVKDevice::skContext() const noexcept
{
    if (std::this_thread::get_id() == m_mainThread)
    {
        if (!m_skContext)
            m_skContext = makeSkContext();
        return m_skContext;
    }

    std::lock_guard<std::mutex> lock { m_skContextsMutex };
    auto &ctx { m_skContexts[std::this_thread::get_id()] };
    if (!ctx)
        ctx = makeSkContext();
    return ctx;
}

bool RVKDevice::initFormats() noexcept
{
    const auto probeNative = [this](RFormat drm, VkFormat vk)
    {
        VkFormatProperties props {};
        vkGetPhysicalDeviceFormatProperties(m_physicalDevice, vk, &props);

        const bool optSampled { (props.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0 };
        const bool optColor   { (props.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) != 0 };

        if (optSampled)
            m_textureFormats.add(drm, DRM_FORMAT_MOD_INVALID);
        if (optColor)
            m_renderFormats.add(drm, DRM_FORMAT_MOD_INVALID);
    };

    const auto probeModifiers = [this](RFormat drm, VkFormat vk)
    {
        VkDrmFormatModifierPropertiesListEXT modList {};
        modList.sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT;

        VkFormatProperties2 props2 {};
        props2.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
        props2.pNext = &modList;

        vkGetPhysicalDeviceFormatProperties2(m_physicalDevice, vk, &props2);

        if (modList.drmFormatModifierCount == 0)
            return;

        std::vector<VkDrmFormatModifierPropertiesEXT> mods { modList.drmFormatModifierCount };
        modList.pDrmFormatModifierProperties = mods.data();
        vkGetPhysicalDeviceFormatProperties2(m_physicalDevice, vk, &props2);

        for (const auto &mod : mods)
        {
            const bool sampled { (mod.drmFormatModifierTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0 };
            const bool color   { (mod.drmFormatModifierTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) != 0 };

            if (sampled)
                m_dmaTextureFormats.add(drm, mod.drmFormatModifier);
            if (color)
                m_dmaRenderFormats.add(drm, mod.drmFormatModifier);
        }
    };

    for (RFormat drm : RDRMFormat::SupportedFormats())
    {
        const VkFormat vk { RVKFormat::FromDRM(drm) };
        if (vk == VK_FORMAT_UNDEFINED)
            continue;

        probeNative(drm, vk);

        if (m_ext.EXT_image_drm_format_modifier)
            probeModifiers(drm, vk);
    }

    // DMA formats are a subset available for import/export; fold them into the generic sets.
    m_textureFormats = RDRMFormatSet::Union(m_textureFormats, m_dmaTextureFormats);
    m_renderFormats = RDRMFormatSet::Union(m_renderFormats, m_dmaRenderFormats);

    const char *env { std::getenv("CZ_REAM_VK_LOG_LEVEL") };
    if (env && static_cast<UInt32>(atoi(env)) >= CZTrace)
    {
        log(CZDebug, "VK DMA Texture Formats:");
        m_dmaTextureFormats.log();
        log(CZDebug, "VK DMA Render Formats:");
        m_dmaRenderFormats.log();
    }

    return true;
}
