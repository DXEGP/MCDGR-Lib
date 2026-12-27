module;

#include <initguid.h>
#include "_d3d12_module_prelude.h"
#include "d3d12_frame_calls.h"
#include <span>
#include "mcdr_rt_state.h"

#include "mcdr_rtx_support.h"

#include "mcdr_dlss_impl.h"
#include "mcdr_abi.h"
#include <bit>
#include <charconv>
#include <ranges>
#include <condition_variable>
#include <cstdio>
#include <cwchar>
#include <map>
#include <process.h>
#include <psapi.h>
#include <unordered_set>
#pragma comment(lib, "psapi.lib")
#if __has_include(<sl.h>)
#include <sl.h>
#include <sl_dlss.h>
#include <sl_dlss_g.h>
#define MCDR_HAVE_STREAMLINE 1
#else
#define MCDR_HAVE_STREAMLINE 0
#endif

#include <nlohmann/json.hpp>

module mcdr.d3d12.device;

import mcdr.error;
import mcdr.d3d12.async_executor;
import mcdr.d3d12.async_bundle;
import mcdr.d3d12.async_descriptor;
import mcdr.d3d12.async_fence;

namespace d3d12_mc {

struct TerrainDescriptorPool {
    static constexpr UINT capacity = 65536;
    static constexpr UINT commandContexts = 64;
    static constexpr UINT tableDescriptorsPerSlot = 256;
    static constexpr UINT tableDescriptors = commandContexts * 3u * tableDescriptorsPerSlot;
    std::mutex mutex;
    UINT next = 0;
    uint64_t generation = 0;
    UINT stride = 0;
    std::vector<UINT> freeSlots;
    ComPtr<ID3D12DescriptorHeap> heap;
    ComPtr<IUnknown> deviceIdentity;
};

struct TerrainDescriptorOwner {
    std::shared_ptr<TerrainDescriptorPool> pool;
    ComPtr<ID3D12Resource> resource;
    UINT index = UINT_MAX;

    ~TerrainDescriptorOwner() {
        if (index == UINT_MAX) return;
        const std::lock_guard lock(pool->mutex);
        pool->freeSlots.push_back(index);
    }
};

Dx12Surface* gActiveSurface = nullptr;

namespace {

void invalidateGraphicsBindingReadCache(CommandContext* context) {
    if (!context) return;
    context->graphicsBindingReadCache.clear();
    context->graphicsBindingReadCacheValid = false;
    context->registeredRangesApplied = false;
}

DeviceContext* makeDeviceContext() {
    return new DeviceContext();
}

DeviceContext& gCtx = *makeDeviceContext();
std::mutex gQueueSubmissionMutex;
std::mutex gAsyncSubmissionMutex;
std::mutex gRecordingContextsMutex;
std::unordered_map<void*, CommandContext*> gRecordingContexts;
std::mutex gLiveBuffersMutex;
std::unordered_set<Dx12Object*> gLiveBuffers;
std::atomic<uint64_t> gNextObjectGeneration{1};
std::atomic<uint64_t> gNextCommandContextGeneration{1};
std::atomic<uint64_t> gTerrainDescriptorWrites{0};
constexpr uint32_t kGpuTimingBegin = 0;
constexpr uint32_t kGpuTimingEnd = 7;
constexpr uint32_t kGpuTimingQueries = kGpuTimingTerrainCopyEnd + 1;
std::atomic<uint64_t> gGpuTimingGeneration{0};
std::mutex gGpuTimingMutex;
uint64_t gNextGpuTimingSequence = 0;
uint64_t gLatestGpuTimingSequence = 0;
std::array<uint64_t, kGpuTimingEnd> gLatestGpuTimings{};
void publishCompletedGpuListTimings(CommandContext& context, UINT64 completed);
constexpr int kTerrainRawSrvUsage = 0x10000;
constexpr int kPackGeometryUsage = 0x20000;
constexpr int kCopySrcUsage = 16;
constexpr int kMapWriteUsage = 2;
constexpr int kTerrainInputUsage = kTerrainRawSrvUsage | kMapWriteUsage | kCopySrcUsage;
constexpr UINT64 kVertexPageBytes = 16ull * 1024 * 1024;
constexpr UINT64 kFirstVertexPageBytes = 4ull * 1024 * 1024;
constexpr UINT64 kTerrainInputPageBytes = 512ull * 1024;
constexpr int kCompactVertexUsage = kTerrainRawSrvUsage | kCopySrcUsage | 8 /* COPY_DST */ | 32 /* VERTEX */;

struct PendingDelete {
    Dx12Object* obj;
    UINT64 requiredFence;
};

std::vector<UINT> gFreeSrvSlots;
std::vector<UINT> gFreeSamplerSlots;
std::mutex gFreeSlotMutex;
std::unordered_map<ID3D12Resource*, UINT> gPostprocessSrvSlots;
std::mutex gPostprocessSrvMutex;
std::mutex gPostprocessSamplerMutex;
std::mutex gBufferSrvMutex;
std::mutex gDeviceInitMutex;
std::condition_variable gPipelineCreationsDrained;
uint32_t gActivePipelineCreations = 0;
std::atomic<int> gOpenListCount{0};
std::atomic<bool> gDeviceClosing{false};
std::atomic<bool> gDeviceReady{false};

class PipelineCreationLease {
public:
    PipelineCreationLease() {
        const std::lock_guard lock(gDeviceInitMutex);
        if (gDeviceClosing.load(std::memory_order_acquire) || !gDeviceReady.load(std::memory_order_acquire)) return;
        ++gActivePipelineCreations;
        acquired_ = true;
    }

    PipelineCreationLease(const PipelineCreationLease&) = delete;
    PipelineCreationLease& operator=(const PipelineCreationLease&) = delete;

    ~PipelineCreationLease() {
        if (!acquired_) return;
        bool drained = false;
        {
            const std::lock_guard lock(gDeviceInitMutex);
            drained = --gActivePipelineCreations == 0;
        }
        if (drained) gPipelineCreationsDrained.notify_all();
    }

    explicit operator bool() const { return acquired_; }

private:
    bool acquired_ = false;
};

// Only successful queue signals publish retirement progress. A list may be closed but not submitted yet.
std::atomic<UINT64> gRetirementFence{0};
std::atomic<UINT64> gClosedListsFence{0};
void publishRetirementFence(UINT64 value) {
    gRetirementFence.store(value, std::memory_order_release);
    if (gOpenListCount.load(std::memory_order_acquire) == 0)
        gClosedListsFence.store(value, std::memory_order_release);
}

struct ReleaseBatch {
    Dx12Object* first = nullptr;
    Dx12Object* last = nullptr;

    void append(Dx12Object* object) {
        if (last) last->releaseNext = object;
        else first = object;
        last = object;
    }
};

struct TerrainPageReserve {
    D3D12_HEAP_TYPE heap;
    int usage;
    UINT64 bytes;
    size_t limit;
    std::array<Dx12Object*, 2> pages{};
    size_t count = 0;
    bool refill = false;
    uint64_t hits = 0;
    uint64_t misses = 0;

    Dx12Object* take(UINT64 capacity) {
        if (capacity != bytes) return nullptr;
        if (!count) {
            ++misses;
            return nullptr;
        }
        ++hits;
        return std::exchange(pages[--count], nullptr);
    }
};

struct DeviceRetirement {
    std::mutex mutex;
    std::condition_variable work;
    std::condition_variable drained;
    std::vector<PendingDelete> pending;
    ReleaseBatch ready;
    TerrainPageReserve compact{D3D12_HEAP_TYPE_DEFAULT, kCompactVertexUsage, kVertexPageBytes, 1};
    TerrainPageReserve inputs{D3D12_HEAP_TYPE_UPLOAD, kTerrainInputUsage, kTerrainInputPageBytes, 2};
    HANDLE thread = nullptr;
    bool busy = false;
    bool stopping = false;
    std::atomic<size_t> pendingCount{0};
    std::atomic<Dx12Object*> releasing{nullptr};

    TerrainPageReserve* nextRefill() {
        for (auto* reserve : {&compact, &inputs}) {
            if (reserve->refill) return reserve;
        }
        return nullptr;
    }

    // Only the consumer publishes handles. The worker fills one storage slot outside this lock.
    Dx12Object* requestPage(TerrainPageReserve& reserve, UINT64 capacity) {
        auto* page = reserve.take(capacity);
        if (!reserve.refill && reserve.count < reserve.limit && !stopping &&
            !gDeviceClosing.load(std::memory_order_acquire)) {
            reserve.refill = true;
            work.notify_one();
        }
        return page;
    }
};
DeviceRetirement gRetirement;
std::mutex gTerrainStatsMutex;

using BufferPoolKey = std::pair<D3D12_HEAP_TYPE, UINT64>;
std::multimap<BufferPoolKey, Dx12Object*> gFreeBuffers;
size_t gFreeBufferBytes = 0;
std::mutex gFreeBufferMutex;
uint64_t gFreeBufferFrame = 1;
constexpr size_t kMaxFreeBufferBytes = 96ull * 1024 * 1024;
constexpr int kBufferUavUsage = 1024;

constexpr UINT64 committedBufferBytes(UINT64 capacity) {
    constexpr UINT64 alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    return (capacity + alignment - 1) & ~(alignment - 1);
}

struct BufferTraffic {
    uint64_t count = 0;
    uint64_t bytes = 0;
    void add(uint64_t capacity) {
        ++count;
        bytes += capacity;
    }
};

struct TerrainPagePool {
    static constexpr uint64_t maxBytes = 192ull * 1024 * 1024;
    static constexpr uint64_t idleFrames = 1200;
    struct Slot {
        Dx12Object* buffer = nullptr;
        uint64_t frame = 0;
    };
    std::array<Slot, 64> slots{};
    uint64_t bytes = 0;
    uint64_t frame = 0;
    uint64_t requests = 0;
    uint64_t hits = 0;
    BufferTraffic pooled;
    BufferTraffic queued;
    BufferTraffic released;

    Dx12Object* take(D3D12_HEAP_TYPE heap, UINT64 capacity, int usage) {
        ++requests;
        for (auto& slot : slots) {
            auto* buffer = slot.buffer;
            if (!buffer || buffer->heapType != heap || buffer->bufferCapacity != capacity ||
                buffer->usage != usage) continue;
            const auto& srv = buffer->terrainRawSrv;
            if (!srv.lease) continue;
            const auto* owner = static_cast<const TerrainDescriptorOwner*>(srv.lease.get());
            if (owner->pool != gCtx.terrainDescriptors || owner->resource.Get() != buffer->resource.Get() ||
                owner->index != srv.index || !srv.generation || srv.lease.use_count() != 1 ||
                buffer->recordingReferences.load(std::memory_order_acquire) != 0) continue;
            ++hits;
            bytes -= capacity;
            slot = {};
            return buffer;
        }
        return nullptr;
    }

    bool put(Dx12Object* buffer) {
        if (buffer->bufferCapacity > maxBytes - bytes || buffer->terrainRawSrv.lease.use_count() != 1)
            return false;
        for (auto& slot : slots) {
            if (slot.buffer) continue;
            slot = {buffer, frame};
            bytes += buffer->bufferCapacity;
            pooled.add(buffer->bufferCapacity);
            return true;
        }
        return false;
    }

    void expire(ReleaseBatch& ready) {
        ++frame;
        for (auto& slot : slots) {
            if (!slot.buffer || frame - slot.frame < idleFrames) continue;
            bytes -= slot.buffer->bufferCapacity;
            queued.add(slot.buffer->bufferCapacity);
            ready.append(slot.buffer);
            slot = {};
            break;
        }
    }
};
TerrainPagePool gTerrainPages;

Dx12Object* takePooledBuffer(D3D12_HEAP_TYPE heapType, UINT64 capacity) {
    const std::lock_guard lock(gFreeBufferMutex);
    const auto best = gFreeBuffers.lower_bound(BufferPoolKey{heapType, capacity});
    if (best == gFreeBuffers.end() || best->first.first != heapType) return nullptr;
    // Small draws must not pin entire terrain pages while the next upload allocates replacements.
    const auto requestedBytes = committedBufferBytes(capacity);
    if (committedBufferBytes(best->first.second) > requestedBytes + requestedBytes / 4) return nullptr;
    Dx12Object* obj = best->second;
    gFreeBufferBytes -= committedBufferBytes(best->first.second);
    gFreeBuffers.erase(best);
    return obj;
}

UINT gNextSrv = 0;
UINT gNextRtv = 0;
UINT gNextFrameRtv = 0;
UINT gNextDsv = 0;
UINT gFrameViewGeneration = 1;
UINT gNextSampler = 1;

constexpr UINT kSrvHeapSize = 262144;
constexpr UINT kTerrainDrawTableBase = kSrvHeapSize + TerrainDescriptorPool::capacity;
constexpr UINT kOrdinaryCbvTableBase = kTerrainDrawTableBase + TerrainDescriptorPool::tableDescriptors;
constexpr UINT kOrdinaryCbvPages = 512;
constexpr UINT kOrdinaryCbvsPerPage = 256;
std::array<bool, TerrainDescriptorPool::commandContexts> gTerrainDrawContexts{};
std::array<bool, kOrdinaryCbvPages> gOrdinaryCbvPages{};
constexpr UINT kRtvHeapSize = 2048;
constexpr UINT kFrameRtvHeapSize = 256;
constexpr UINT kDsvHeapSize = 256;
constexpr UINT kSamplerHeapSize = 2048;
constexpr UINT kDrawHeapPerFrame = kAsyncSyncRingReserve + kAsyncWorkerSlotsPerSection;
constexpr UINT kDrawHeapSections = 4;
constexpr UINT kDrawHeapSize = kDrawHeapPerFrame * kDrawHeapSections;
constexpr UINT kOrdinaryRootCbvs = 14;
constexpr UINT kOrdinaryBindings = 64;
constexpr UINT kOrdinaryExtraCbvs = kOrdinaryRootCbvs;
constexpr UINT kOrdinarySrvIndices = kOrdinaryExtraCbvs + 1;
constexpr UINT kOrdinaryMaterialIndex = kOrdinarySrvIndices + 1;
constexpr UINT kOrdinaryPushConstants = kOrdinaryMaterialIndex + 1;
constexpr UINT kOrdinaryPushDwords = 32;
constexpr UINT kGraphicsMaterialPageBytes = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
constexpr UINT kGraphicsMaterialRecordsPerPage = 120; // MCDRMaterials in ordinary_bindless.hlsli
static_assert(kGraphicsMaterialRecordsPerPage * sizeof(GpuMaterialRecord) <= kGraphicsMaterialPageBytes);
static_assert(kOrdinaryBindings * sizeof(UINT) == D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

UINT syncRingCapacity() { return gCtx.syncRingReserve > 0 ? gCtx.syncRingReserve : kDrawHeapPerFrame; }

std::atomic<uint64_t> gStatTexCreate{0};
std::atomic<uint64_t> gStatBufCreate{0};
std::atomic<uint64_t> gStatPsoCreate{0};
std::atomic<long long> gLiveTex{0};
std::atomic<long long> gLiveBuf{0};
std::atomic<long long> gLiveUploadBytes{0};
std::atomic<long long> gLiveGpuUploadBytes{0};
std::atomic<long long> gLiveCustomBytes{0};
std::atomic<long long> gLiveDefaultBytes{0};
std::atomic<long long> gLiveReadbackBytes{0};

void accountLiveBuffer(D3D12_HEAP_TYPE heapType, long long bytes) {
    if (heapType == D3D12_HEAP_TYPE_UPLOAD) gLiveUploadBytes += bytes;
    else if (heapType == D3D12_HEAP_TYPE_GPU_UPLOAD) gLiveGpuUploadBytes += bytes;
    else if (heapType == D3D12_HEAP_TYPE_CUSTOM) gLiveCustomBytes += bytes;
    else if (heapType == D3D12_HEAP_TYPE_READBACK) gLiveReadbackBytes += bytes;
    else gLiveDefaultBytes += bytes;
}

std::atomic<uint64_t> gStatEncoderCreate{0};

size_t pendingDeletesCount() {
    return gRetirement.pendingCount.load(std::memory_order_relaxed);
}

void releaseDeviceObjects(ReleaseBatch batch) {
    while (batch.first) {
        std::unique_ptr<Dx12Object> object(batch.first);
        batch.first = std::exchange(object->releaseNext, nullptr);
        const auto capacity = object->bufferCapacity;
        const bool terrain = object->terrainRawSrv.lease != nullptr;
        if (object->kind == Dx12Object::Kind::Buffer) {
            const auto committedBytes = committedBufferBytes(capacity);
            if (object->mappedPtr) unmapBuffer(object.get());
            if (!terrain && !object->pooledFrame && !gDeviceClosing.load(std::memory_order_acquire) &&
                object->heapType != D3D12_HEAP_TYPE_READBACK &&
                !(object->usage & kBufferUavUsage)) {
                const std::lock_guard lock(gFreeBufferMutex);
                if (committedBytes <= kMaxFreeBufferBytes - gFreeBufferBytes) {
                    object->pooledFrame = gFreeBufferFrame;
                    gFreeBuffers.emplace(BufferPoolKey{object->heapType, capacity}, object.get());
                    gFreeBufferBytes += committedBytes;
                    object.release();
                    continue;
                }
            }
            --gLiveBuf;
            accountLiveBuffer(object->heapType, -static_cast<long long>(committedBytes));
        } else if (object->kind == Dx12Object::Kind::Texture) {
            --gLiveTex;
        }
        gRetirement.releasing.store(object.get(), std::memory_order_relaxed);
        object.reset();
        gRetirement.releasing.store(nullptr, std::memory_order_relaxed);
        if (terrain) {
            const std::lock_guard lock(gTerrainStatsMutex);
            gTerrainPages.released.add(capacity);
        }
    }
}

D3D12_RESOURCE_STATES initialStateFor(D3D12_HEAP_TYPE heap) {
    switch (heap) {
        case D3D12_HEAP_TYPE_GPU_UPLOAD:
        case D3D12_HEAP_TYPE_UPLOAD: return D3D12_RESOURCE_STATE_GENERIC_READ;
        case D3D12_HEAP_TYPE_READBACK: return D3D12_RESOURCE_STATE_COPY_DEST;
        default: return D3D12_RESOURCE_STATE_COMMON;
    }
}

HRESULT commitBufferStorage(Dx12Object& buffer) {
    D3D12_HEAP_PROPERTIES heap{};
    if (buffer.heapType == D3D12_HEAP_TYPE_CUSTOM) {
        heap = gCtx.device->GetCustomHeapProperties(0, D3D12_HEAP_TYPE_UPLOAD);
    } else {
        heap.Type = buffer.heapType;
    }

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = buffer.bufferCapacity;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    if (buffer.usage & kBufferUavUsage) desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ++gStatBufCreate;
    const auto result = frame_calls::createCommittedResource(gCtx.device, &heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                              initialStateFor(buffer.heapType), nullptr,
                                                              IID_PPV_ARGS(&buffer.resource));
    if (SUCCEEDED(result)) {
        buffer.bufferAddress = buffer.resource->GetGPUVirtualAddress();
        buffer.bufferFlags = desc.Flags;
    }
    return result;
}

// The reserve holds unpublished storage. Only the consuming request creates a live handle.
Dx12Object* prepareTerrainPage(const TerrainPageReserve& reserve) {
    std::unique_ptr<Dx12Object> page(new (std::nothrow) Dx12Object());
    if (!page) return nullptr;
    page->heapType = reserve.heap;
    page->usage = reserve.usage;
    page->bufferCapacity = reserve.bytes;
    page->size = reserve.bytes;
    const auto result = commitBufferStorage(*page);
    if (FAILED(result)) {
        DBG_LOG_DEBUG("Terrain page preallocation failed: 0x%08lx", static_cast<unsigned long>(result));
        return nullptr;
    }
    if (page->usage & kTerrainRawSrvUsage) {
        auto srv = acquireTerrainRawDescriptor(page->resource.Get(), 0, page->bufferCapacity, TerrainRawAccess::Read);
        if (!srv) {
            DBG_LOG_DEBUG("Terrain page SRV failed: %s", srv.error().message.c_str());
            return nullptr;
        }
        page->terrainRawSrv = std::move(*srv);
    }
    if (page->heapType != D3D12_HEAP_TYPE_DEFAULT) {
        if (const auto mapped = mapBuffer(page.get(), 0, page->size, false, true); !mapped) {
            DBG_LOG_DEBUG("Terrain page premapping failed: %s", mapped.error().message.c_str());
            return nullptr;
        }
    }
    ++gLiveBuf;
    accountLiveBuffer(page->heapType, static_cast<long long>(committedBufferBytes(page->bufferCapacity)));
    return page.release();
}

unsigned __stdcall deferredReleaseThreadFunc(void*) {
    SetThreadDescription(GetCurrentThread(), L"MCDR resource release");
    std::unique_lock lock(gRetirement.mutex);
    for (;;) {
        gRetirement.work.wait(lock, [] {
            return gRetirement.stopping || gRetirement.ready.first || gRetirement.nextRefill();
        });
        if (gRetirement.stopping && !gRetirement.ready.first) break;
        const auto batch = std::exchange(gRetirement.ready, {});
        auto* reserve = batch.first ? nullptr : gRetirement.nextRefill();
        gRetirement.busy = true;
        lock.unlock();
        Dx12Object* page = nullptr;
        if (batch.first) releaseDeviceObjects(batch);
        else if (reserve && !gDeviceClosing.load(std::memory_order_acquire)) page = prepareTerrainPage(*reserve);
        lock.lock();
        if (reserve) {
            if (page) reserve->pages[reserve->count++] = page;
            reserve->refill = page && reserve->count < reserve->limit && !gDeviceClosing.load();
        }
        gRetirement.busy = false;
        gRetirement.drained.notify_all();
    }
    return 0;
}

bool startDeferredReleaseThread() {
    std::unique_lock lock(gRetirement.mutex);
    if (gRetirement.thread) return !gRetirement.stopping;
    gRetirement.stopping = false;
    gRetirement.inputs.heap = gCtx.caps.writeOnlyUploadHeap();
    gRetirement.thread = reinterpret_cast<HANDLE>(
        _beginthreadex(nullptr, 0, deferredReleaseThreadFunc, nullptr, 0, nullptr));
    if (!gRetirement.thread) return false;
    if (SetThreadPriority(gRetirement.thread, THREAD_PRIORITY_BELOW_NORMAL)) return true;
    gRetirement.stopping = true;
    lock.unlock();
    gRetirement.work.notify_one();
    WaitForSingleObject(gRetirement.thread, INFINITE);
    CloseHandle(std::exchange(gRetirement.thread, nullptr));
    return false;
}

int popFreeSrvSlot() {
    const std::scoped_lock lock(gFreeSlotMutex);
    if (!gFreeSrvSlots.empty()) {
        const auto slot = static_cast<int>(gFreeSrvSlots.back());
        gFreeSrvSlots.pop_back();
        return slot;
    }
    return gNextSrv < kSrvHeapSize ? static_cast<int>(gNextSrv++) : -1;
}

int popFreeSamplerSlot() {
    std::lock_guard<std::mutex> lk(gFreeSlotMutex);
    if (gFreeSamplerSlots.empty()) return -1;
    int slot = static_cast<int>(gFreeSamplerSlots.back());
    gFreeSamplerSlots.pop_back();
    return slot;
}

size_t freeSrvSlotCount() {
    std::lock_guard<std::mutex> lk(gFreeSlotMutex);
    return gFreeSrvSlots.size();
}

size_t freeSamplerSlotCount() {
    std::lock_guard<std::mutex> lk(gFreeSlotMutex);
    return gFreeSamplerSlots.size();
}

mcdr::Result<int> allocSrvSlot() {
    int slot = popFreeSrvSlot();
    if (slot >= 0) return slot;
    if (gOpenListCount == 0 && pendingDeletesCount() > 0) {
        flushPendingDeletes();
        slot = popFreeSrvSlot();
        if (slot >= 0) return slot;
    }
    return mcdr::err("allocSrvSlot", "Persistent SRV heap is exhausted");
}

mcdr::Result<int> allocSamplerSlot() {
    int slot = popFreeSamplerSlot();
    if (slot >= 0) return slot;
    if (gNextSampler >= kSamplerHeapSize && gOpenListCount == 0 && pendingDeletesCount() > 0) {
        flushPendingDeletes();
        slot = popFreeSamplerSlot();
        if (slot >= 0) return slot;
    }
    if (gNextSampler >= kSamplerHeapSize) {
        return mcdr::err("allocSamplerSlot",
                         "sampler heap exhausted (next=" + std::to_string(
                             static_cast<long long>(gNextSampler)) +
                         " free=" + std::to_string(static_cast<long long>(freeSamplerSlotCount())) +
                         " pending=" + std::to_string(static_cast<long long>(pendingDeletesCount())) +
                         " openLists=" + std::to_string(gOpenListCount.load()) + ")");
    }
    return static_cast<int>(gNextSampler++);
}

bool createHeap(ID3D12Device* dev, D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count,
                D3D12_DESCRIPTOR_HEAP_FLAGS flags, ComPtr<ID3D12DescriptorHeap>& out) {
    D3D12_DESCRIPTOR_HEAP_DESC desc{};
    desc.Type = type;
    desc.NumDescriptors = count;
    desc.Flags = flags;
    return SUCCEEDED(dev->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&out)));
}

std::string queryAdapterName(ID3D12Device* dev) {
    ComPtr<IDXGIFactory4> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return "<factory failed>";
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(factory->EnumAdapterByLuid(dev->GetAdapterLuid(), IID_PPV_ARGS(&adapter))))
        return "<enum adapter failed>";
    DXGI_ADAPTER_DESC desc{};
    if (FAILED(adapter->GetDesc(&desc))) return "<get desc failed>";
    char name[256] = {};
    WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof(name), nullptr, nullptr);
    return name;
}

std::string deviceStatusText() {
    std::string s;
    if (!gCtx.device) return s;
    HRESULT reason = gCtx.device->GetDeviceRemovedReason();
    s += "GetDeviceRemovedReason=" + formatBackendResult(reason);
    if (gCtx.infoQueue) {
        UINT64 count = gCtx.infoQueue->GetNumStoredMessages();
        UINT64 start = count > 24 ? count - 24 : 0;
        for (UINT64 i = start; i < count; ++i) {
            SIZE_T len = 0;
            if (FAILED(gCtx.infoQueue->GetMessage(static_cast<UINT>(i), nullptr, &len))) continue;
            std::vector<char> buf(len > 0 ? len : 1);
            auto msg = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
            if (SUCCEEDED(gCtx.infoQueue->GetMessage(static_cast<UINT>(i), msg, &len))) {
                s += " | msg[" + std::to_string(static_cast<long long>(i)) + "](";
                s += msg->pDescription ? msg->pDescription : "";
                s += ")";
            }
        }
    }
    return s;
}

void dumpInfoQueueMessages() {
    if (!gCtx.infoQueue) return;
    UINT64 count = gCtx.infoQueue->GetNumStoredMessages();
    if (count == 0) return;
    UINT64 start = count > 16 ? count - 16 : 0;
    for (UINT64 i = start; i < count; ++i) {
        SIZE_T len = 0;
        if (FAILED(gCtx.infoQueue->GetMessage(static_cast<UINT>(i), nullptr, &len))) continue;
        std::vector<char> buf(len > 0 ? len : 1);
        auto msg = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
        if (SUCCEEDED(gCtx.infoQueue->GetMessage(static_cast<UINT>(i), msg, &len))) {
            auto sev = "?";
            switch (msg->Severity) {
                case D3D12_MESSAGE_SEVERITY_CORRUPTION: sev = "CORRUPTION";
                    break;
                case D3D12_MESSAGE_SEVERITY_ERROR: sev = "ERROR";
                    break;
                case D3D12_MESSAGE_SEVERITY_WARNING: sev = "WARNING";
                    break;
                case D3D12_MESSAGE_SEVERITY_INFO: sev = "INFO";
                    break;
                default: break;
            }
            const int sevInt = msg->Severity;
            if (sevInt <= static_cast<int>(D3D12_MESSAGE_SEVERITY_ERROR)) {
                dbgLogError("InfoQueue[%s] %s", sev, msg->pDescription ? msg->pDescription : "");
            } else if (sevInt == static_cast<int>(D3D12_MESSAGE_SEVERITY_WARNING)) {
                dbgLogWarn("InfoQueue[%s] %s", sev, msg->pDescription ? msg->pDescription : "");
            } else {
                dbgLogInfo("InfoQueue[%s] %s", sev, msg->pDescription ? msg->pDescription : "");
            }
        }
    }
    gCtx.infoQueue->ClearStoredMessages();
}

}

void logDeviceStatus(const char* tag) {
    const std::string s = deviceStatusText();
    if (s.empty()) return;
    dbgLogError("%s: device status: %s", tag, s.c_str());
}

bool deviceRemoved() {
    if (!gCtx.device) return true;
    return gCtx.device->GetDeviceRemovedReason() != S_OK;
}

namespace {

// The producer owns a closed object until both its GPU work and every recording lease retire.
void collectRetiredObjects() {
    const auto completed = gCtx.queueFence->GetCompletedValue();
    if (completed == UINT64_MAX) return;
    const auto closed = gClosedListsFence.load(std::memory_order_acquire);
    const auto safe = (std::min)(completed, closed);
    auto& pending = gRetirement.pending;
    size_t kept = 0;
    for (const auto item : pending) {
        auto* object = item.obj;
        if (item.requiredFence > safe || object->recordingReferences.load(std::memory_order_acquire)) {
            pending[kept++] = item;
            continue;
        }
        if (object->descSlot >= 0 || !object->bufferSrvs.empty()) {
            const std::lock_guard lock(gFreeSlotMutex);
            if (object->descSlot >= 0) {
                auto& slots = object->kind == Dx12Object::Kind::Sampler ? gFreeSamplerSlots : gFreeSrvSlots;
                slots.push_back(static_cast<UINT>(object->descSlot));
                object->descSlot = -1;
            }
            for (const auto& view : object->bufferSrvs) gFreeSrvSlots.push_back(view.index);
            object->bufferSrvs.clear();
        }
        if (object->terrainRawSrv.lease) {
            if (!(object->usage & kBufferUavUsage) && gTerrainPages.put(object)) continue;
            gTerrainPages.queued.add(object->bufferCapacity);
        }
        releasePersistentPostprocessSrv(object->resource.Get());
        gRetirement.ready.append(object);
    }
    pending.resize(kept);
    gRetirement.pendingCount.store(kept, std::memory_order_relaxed);
}

bool drainDeviceRetirement() {
    std::unique_lock lock(gRetirement.mutex);
    if (!gRetirement.thread) return gRetirement.pending.empty();
    const std::array reserves{&gRetirement.compact, &gRetirement.inputs};
    for (auto* reserve : reserves) reserve->refill = false;
    for (;;) {
        if (gRetirement.ready.first) gRetirement.work.notify_one();
        gRetirement.drained.wait(lock, [] { return !gRetirement.busy && !gRetirement.ready.first; });
        if (gRetirement.pending.empty()) break;
        // Releasing a view drops a reference to its source texture.
        const auto before = gRetirement.pending.size();
        collectRetiredObjects();
        if (before == gRetirement.pending.size()) return false;
    }
    for (auto* reserve : reserves) {
        for (auto* page : reserve->pages) {
            if (page) gRetirement.ready.append(page);
        }
        *reserve = TerrainPageReserve{reserve->heap, reserve->usage, reserve->bytes, reserve->limit};
    }
    for (auto& slot : gTerrainPages.slots) {
        if (slot.buffer) gRetirement.ready.append(std::exchange(slot.buffer, nullptr));
    }
    {
        const std::lock_guard poolLock(gFreeBufferMutex);
        for (const auto& entry : gFreeBuffers) gRetirement.ready.append(entry.second);
        gFreeBuffers.clear();
        gFreeBufferBytes = 0;
    }
    gRetirement.stopping = true;
    lock.unlock();
    gRetirement.work.notify_one();
    if (WaitForSingleObject(gRetirement.thread, INFINITE) != WAIT_OBJECT_0) return false;
    lock.lock();
    CloseHandle(std::exchange(gRetirement.thread, nullptr));
    gTerrainPages = {};
    return true;
}

}

void flushPendingDeletes() {
    const std::lock_guard lock(gRetirement.mutex);
    if (!gRetirement.thread || gRetirement.stopping || gRetirement.pending.empty()) return;
    collectRetiredObjects();
    if (gRetirement.ready.first) gRetirement.work.notify_one();
}

void retirePresentedFrame() {
    const std::lock_guard lock(gRetirement.mutex);
    if (!gRetirement.thread || gRetirement.stopping) return;
    gTerrainPages.expire(gRetirement.ready);
    constexpr uint64_t sweepInterval = 60;
    if (gTerrainPages.frame % sweepInterval == 0) {
        const std::lock_guard poolLock(gFreeBufferMutex);
        gFreeBufferFrame += sweepInterval;
        size_t remaining = 32;
        for (auto it = gFreeBuffers.begin(); it != gFreeBuffers.end() && remaining;) {
            auto* buffer = it->second;
            if (gFreeBufferFrame - buffer->pooledFrame < TerrainPagePool::idleFrames) {
                ++it;
                continue;
            }
            gFreeBufferBytes -= committedBufferBytes(buffer->bufferCapacity);
            gRetirement.ready.append(buffer);
            it = gFreeBuffers.erase(it);
            --remaining;
        }
    }
    if (!gRetirement.pending.empty()) collectRetiredObjects();
    if (gRetirement.ready.first) gRetirement.work.notify_one();
}

void dumpPendingDeleteCrashContext() {
    std::fprintf(stderr, "FATAL context: pendingDeletes=%zu openLists=%d releasing=%p\n",
                 pendingDeletesCount(), gOpenListCount.load(),
                 static_cast<void*>(gRetirement.releasing.load(std::memory_order_relaxed)));
}

void recordPipelineCreation() { ++gStatPsoCreate; }

void dumpDeviceMessages() { dumpInfoQueueMessages(); }

UINT syncDrawDescriptorCapacity() { return syncRingCapacity(); }

double nowMs() {
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) * 1000.0 / static_cast<double>(f.QuadPart);
}

namespace {

constexpr D3D_FEATURE_LEVEL kRequiredFeatureLevel = D3D_FEATURE_LEVEL_12_2;

constexpr D3D_FEATURE_LEVEL kProbeLevels[] = {
    D3D_FEATURE_LEVEL_12_2, D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0,
    D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
};

using PFN_SL_D3D12CreateDevice = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);

PFN_SL_D3D12CreateDevice interposerCreateDeviceFn() {
    static const PFN_SL_D3D12CreateDevice fn = []() -> PFN_SL_D3D12CreateDevice {
        const bool want = mcdr_dlss_streamline_requested() != 0;
        if (!want) return nullptr;
        HMODULE self = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                reinterpret_cast<LPCWSTR>(reinterpret_cast<void*>(&interposerCreateDeviceFn)),
                                &self)) {
            return nullptr;
        }
        wchar_t path[MAX_PATH] = {};
        if (!GetModuleFileNameW(self, path, MAX_PATH)) return nullptr;
        std::wstring modulePath(path);
        const auto slash = modulePath.find_last_of(L"\\/");
        if (slash == std::wstring::npos) return nullptr;
        const std::wstring dir = modulePath.substr(0, slash + 1);
        HMODULE mod = LoadLibraryW((dir + L"sl.interposer.dll").c_str());
        if (mod == nullptr) return nullptr;
        return reinterpret_cast<PFN_SL_D3D12CreateDevice>(GetProcAddress(mod, "D3D12CreateDevice"));
    }();
    return fn;
}

HRESULT createD3D12Device(IUnknown* adapter, D3D_FEATURE_LEVEL level, REFIID riid, void** out) {
    const PFN_SL_D3D12CreateDevice proxy = interposerCreateDeviceFn();
    if (proxy != nullptr) {
        return proxy(adapter, level, riid, out);
    }
    return D3D12CreateDevice(adapter, level, riid, out);
}

D3D_FEATURE_LEVEL probeHighestFeatureLevel(IDXGIAdapter* adapter) {
    for (auto level : kProbeLevels) {
        ComPtr<ID3D12Device> probe;
        if (SUCCEEDED(D3D12CreateDevice(adapter, level, IID_PPV_ARGS(&probe)))) {
            return level;
        }
    }
    return static_cast<D3D_FEATURE_LEVEL>(0);
}

std::string adapterDescName(const DXGI_ADAPTER_DESC1& desc) {
    char name[256] = {};
    WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof(name), nullptr, nullptr);
    return name;
}

mcdr::Result<ComPtr<IDXGIAdapter1>> selectDeviceAdapter() {
    constexpr UINT kMaxAdapters = 32;
    std::string report;

    ComPtr<IDXGIFactory6> factory6;
    ComPtr<IDXGIFactory4> factory4;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory6)))) {
        factory6 = nullptr;
    }
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory4)))) {
        return mcdr::err("selectDeviceAdapter", "CreateDXGIFactory failed");
    }

    for (UINT i = 0; i < kMaxAdapters; ++i) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory6) {
            if (FAILED(factory6->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                IID_PPV_ARGS(&adapter)))) {
                break;
            }
        } else if (FAILED(factory4->EnumAdapters1(i, &adapter))) {
            break;
        }
        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(adapter->GetDesc1(&desc))) {
            continue;
        }
        const std::string name = adapterDescName(desc);
        if ((desc.Flags & static_cast<UINT>(DXGI_ADAPTER_FLAG_SOFTWARE)) != 0u) {
            report += "  [software] " + name + "\n";
            continue;
        }
        const D3D_FEATURE_LEVEL best = probeHighestFeatureLevel(adapter.Get());
        report += "  " + name + " -> " + featureLevelName(best) + "\n";
        if (best >= kRequiredFeatureLevel) {
            dbgLogInfo("adapter select: %s (highest FL=%s)", name.c_str(), featureLevelName(best));
            return adapter;
        }
    }

    const std::string noAdapter = "no adapter supports D3D_FEATURE_LEVEL_12_2; candidates:\n" + report;
    dbgLogError("%s", noAdapter.c_str());
    return mcdr::err("selectDeviceAdapter", noAdapter);
}

}

const char* featureLevelName(D3D_FEATURE_LEVEL level) {
    switch (level) {
        case D3D_FEATURE_LEVEL_12_2: return "12_2";
        case D3D_FEATURE_LEVEL_12_1: return "12_1";
        case D3D_FEATURE_LEVEL_12_0: return "12_0";
        case D3D_FEATURE_LEVEL_11_1: return "11_1";
        case D3D_FEATURE_LEVEL_11_0: return "11_0";
        case D3D_FEATURE_LEVEL_10_1: return "10_1";
        case D3D_FEATURE_LEVEL_10_0: return "10_0";
        case D3D_FEATURE_LEVEL_9_3: return "9_3";
        case D3D_FEATURE_LEVEL_9_2: return "9_2";
        case D3D_FEATURE_LEVEL_9_1: return "9_1";
        default: return "unknown";
    }
}

const char* shaderModelName(D3D_SHADER_MODEL model) {
    switch (model) {
        case D3D_SHADER_MODEL_5_1: return "5.1";
        case D3D_SHADER_MODEL_6_0: return "6.0";
        case D3D_SHADER_MODEL_6_1: return "6.1";
        case D3D_SHADER_MODEL_6_2: return "6.2";
        case D3D_SHADER_MODEL_6_3: return "6.3";
        case D3D_SHADER_MODEL_6_4: return "6.4";
        case D3D_SHADER_MODEL_6_5: return "6.5";
        case D3D_SHADER_MODEL_6_6: return "6.6";
        case D3D_SHADER_MODEL_6_7: return "6.7";
        case D3D_SHADER_MODEL_6_8: return "6.8";
        case D3D_SHADER_MODEL_6_9: return "6.9";
        default: break;
    }
    if (model == kShaderModelCeiling) return "6.10";
    return "unknown";
}

const char* shaderModelProfileSuffix(D3D_SHADER_MODEL model) {
    switch (model) {
        case D3D_SHADER_MODEL_6_0: return "6_0";
        case D3D_SHADER_MODEL_6_1: return "6_1";
        case D3D_SHADER_MODEL_6_2: return "6_2";
        case D3D_SHADER_MODEL_6_3: return "6_3";
        case D3D_SHADER_MODEL_6_4: return "6_4";
        case D3D_SHADER_MODEL_6_5: return "6_5";
        case D3D_SHADER_MODEL_6_6: return "6_6";
        case D3D_SHADER_MODEL_6_7: return "6_7";
        case D3D_SHADER_MODEL_6_8: return "6_8";
        case D3D_SHADER_MODEL_6_9: return "6_9";
        default: break;
    }
    if (model == kShaderModelCeiling) return "6_10";
    return "";
}

D3D_SHADER_MODEL effectiveShaderModel(const DeviceContext::Capabilities& caps) {
    return caps.shaderModel < kShaderModelCeiling ? caps.shaderModel : kShaderModelCeiling;
}

namespace {

bool gDlssAvailabilityLogged = false;
bool gDlssWired = false;

int32_t createDlssTexture(CommandContext* ctx, const DlssTextureDesc* desc, void** outObject,
                          void** outResource);
void destroyDlssTexture(CommandContext* ctx, void* object);
int32_t shutdownStreamline();

void wireDlssImpl() {
    if (gDlssWired) {
        return;
    }
    gDlssWired = true;
    mcdr_dlss_install_log(reinterpret_cast<void*>(&dbgLogInfo),
                          reinterpret_cast<void*>(&dbgLogWarn),
                          reinterpret_cast<void*>(&dbgLogError));
    mcdr_dlss_install_texture_ops(reinterpret_cast<void*>(&createDlssTexture),
                                  reinterpret_cast<void*>(&destroyDlssTexture));
    const auto pinTexture = +[](void* list, void* object) -> int32_t {
        auto* context = static_cast<CommandContext*>(recordingContextForCommandList(list));
        if (!context || !object) return 0;
        retainObjectForRecording(context, object);
        return 1;
    };
    mcdr_dlss_install_recording_pin(reinterpret_cast<void*>(pinTexture));
    mcdr_dlss_install_streamline_shutdown(reinterpret_cast<void*>(&shutdownStreamline));
}

void notifyDlssDeviceReady() {
    wireDlssImpl();
    {
        HMODULE self = nullptr;
        wchar_t ownPath[MAX_PATH] = {};
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(reinterpret_cast<void*>(&notifyDlssDeviceReady)),
                               &self) != FALSE &&
            self != nullptr &&
            GetModuleFileNameW(self, ownPath, std::size(ownPath)) > 0) {
            std::wstring dir(ownPath);
            const std::wstring::size_type slash = dir.find_last_of(L"\\/");
            dir.resize(slash == std::wstring::npos ? 0 : slash);
            if (!dir.empty()) {
                wchar_t probe[MAX_PATH] = {};
                std::swprintf(probe, std::size(probe), L"%s\\nvngx_dlss.dll", dir.c_str());
                if (GetFileAttributesW(probe) != INVALID_FILE_ATTRIBUTES) {
                    char utf8[MAX_PATH * 2] = {};
                    const int need = WideCharToMultiByte(CP_UTF8, 0, dir.c_str(),
                                                         static_cast<int>(dir.size()), utf8,
                                                         static_cast<int>(sizeof(utf8)) - 1, nullptr,
                                                         nullptr);
                    if (need > 0) {
                        utf8[need] = '\0';
                        mcdr_dlss_register_vendor_dir(utf8, need + 1);
                    }
                } else {
                    dbgLogInfo("this module's directory has no nvngx_dlss.dll; not registering it "
                        "as the DLSS vendor directory (the JVM can pass the real one via "
                        "mcdr_dx12SetDlssVendorDir)");
                }
            }
        }
    }
    if (char note[512] = {}; true) {
        const int32_t canRun = mcdr_dlss_can_run(gCtx.device.Get());
        char runtimePath[512] = {};
        dbgLogInfo("DLSS NGX init on device-ready: canRun=%d runtime=\"%s\"", canRun,
                   mcdr_dlss_runtime_path());
        mcdr_dlss_query(note, sizeof(note), nullptr, 0, runtimePath, sizeof(runtimePath), nullptr);
        dbgLogInfo("DLSS status after init: %s", note);
    }
    if (gCtx.adapter && gCtx.rtx.ngxRuntime && !gCtx.rtx.ngxRuntimePath.empty()) {
        mcdr_dlss_register_runtime_path(gCtx.rtx.ngxRuntimePath.c_str(),
                                        static_cast<int32_t>(gCtx.rtx.ngxRuntimePath.size() + 1));
    }
    if (gDlssAvailabilityLogged) {
        return;
    }
    gDlssAvailabilityLogged = true;
    const bool adapterOk = gCtx.rtx.dlssSuperResolution;
    dbgLogInfo("DLSS availability: ngxRuntime=%s%s%s%s dlssSupported=%s (why: %s) runtime=%s",
               gCtx.rtx.ngxRuntime ? "yes" : "no",
               (gCtx.rtx.ngxRuntime && !gCtx.rtx.ngxRuntimePath.empty()) ? " \"" : "",
               (gCtx.rtx.ngxRuntime && !gCtx.rtx.ngxRuntimePath.empty())
                   ? gCtx.rtx.ngxRuntimePath.c_str()
                   : "",
               (gCtx.rtx.ngxRuntime && !gCtx.rtx.ngxRuntimePath.empty()) ? "\"" : "",
               adapterOk ? "yes" : "no",
               gCtx.rtx.dlssQueried
                   ? (adapterOk ? "-" : gCtx.rtx.dlssSuperResolutionWhy.c_str())
                   : gCtx.rtx.dlssQueryNote.c_str(),
               gCtx.rtx.ngxNote.empty() ? "-" : gCtx.rtx.ngxNote.c_str());
}

}

void queryDeviceCapabilities(ID3D12Device* device, DeviceContext::Capabilities& caps) {
    caps = DeviceContext::Capabilities{};
    if (!device) {
        return;
    }
    caps.queried = true;
    caps.featureLevel = gCtx.featureLevel;

    static constexpr D3D_SHADER_MODEL kShaderModelProbes[] = {
        static_cast<D3D_SHADER_MODEL>(0x6a),
        D3D_SHADER_MODEL_6_9, D3D_SHADER_MODEL_6_8, D3D_SHADER_MODEL_6_7, D3D_SHADER_MODEL_6_6,
        D3D_SHADER_MODEL_6_5, D3D_SHADER_MODEL_6_4, D3D_SHADER_MODEL_6_3, D3D_SHADER_MODEL_6_2,
        D3D_SHADER_MODEL_6_1, D3D_SHADER_MODEL_6_0, D3D_SHADER_MODEL_5_1,
    };
    for (D3D_SHADER_MODEL probe : kShaderModelProbes) {
        D3D12_FEATURE_DATA_SHADER_MODEL query{};
        query.HighestShaderModel = probe;
        if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &query, sizeof(query)))) {
            caps.shaderModel = query.HighestShaderModel;
            break;
        }
    }

    D3D12_FEATURE_DATA_D3D12_OPTIONS3 options3{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &options3, sizeof(options3)))) {
        caps.barycentricsSupported = options3.BarycentricsSupported != FALSE;
    }

    D3D12_FEATURE_DATA_D3D12_OPTIONS7 options7{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &options7,
        sizeof(options7)))) {
        caps.meshShaderTier = options7.MeshShaderTier;
        caps.samplerFeedbackTier = options7.SamplerFeedbackTier;
    }

    D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5{};
    D3D12_FEATURE_DATA_D3D12_OPTIONS21 options21{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS21, &options21,
        sizeof(options21)))) {
        caps.workGraphsTier = options21.WorkGraphsTier;
    }

    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options5,
        sizeof(options5)))) {
        caps.raytracingTier = options5.RaytracingTier;
    }

    D3D12_FEATURE_DATA_D3D12_OPTIONS6 options6{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS6, &options6,
        sizeof(options6)))) {
        caps.shadingRateTier = options6.VariableShadingRateTier;
        caps.shadingRateImageTileSize = options6.ShadingRateImageTileSize;
        caps.additionalShadingRates = options6.AdditionalShadingRatesSupported != FALSE;
    }

    D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options,
        sizeof(options)))) {
        caps.resourceBindingTier = options.ResourceBindingTier;
    }

    D3D12_FEATURE_DATA_D3D12_OPTIONS12 options12{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &options12,
        sizeof(options12)))) {
        caps.enhancedBarriers = options12.EnhancedBarriersSupported != FALSE;
    }

    D3D12_FEATURE_DATA_D3D12_OPTIONS16 options16{};
    caps.gpuUploadHeap = SUCCEEDED(device->CheckFeatureSupport(
        D3D12_FEATURE_D3D12_OPTIONS16, &options16, sizeof(options16))) && options16.GPUUploadHeapSupported;

    probeDxc(caps);
}


std::string capabilitiesText(const DeviceContext::Capabilities& caps) {
    char buf[512] = {};
    std::snprintf(buf, sizeof(buf),
                  "FL=%s SM=%s(0x%02X)/eff=%s mesh=%d samplerFeedback=%d rt=%d rtMode=%d"
                  "vrs=%d(tile=%u,extra=%d) binding=%d enhancedBarriers=%d barycentrics=%d",
                  featureLevelName(caps.featureLevel), shaderModelName(caps.shaderModel),
                  static_cast<unsigned>(caps.shaderModel),
                  shaderModelProfileSuffix(effectiveShaderModel(caps)),
                  static_cast<int>(caps.meshShaderTier), static_cast<int>(caps.samplerFeedbackTier),
                  static_cast<int>(caps.raytracingTier), mcdr_rt_state_mode(),
                  static_cast<int>(caps.shadingRateTier),
                  caps.shadingRateImageTileSize, caps.additionalShadingRates ? 1 : 0,
                  static_cast<int>(caps.resourceBindingTier), caps.enhancedBarriers ? 1 : 0,
                  caps.barycentricsSupported ? 1 : 0);
    std::string text(buf);
    text += " dxc=";
    text += caps.dxcAvailable ? "yes" : "no";
    if (!caps.dxcProfile.empty()) {
        text += "(" + caps.dxcProfile + ")";
    }
    text += gCtx.rtx.summary();
    return text;
}

static std::string jsonFieldsOf(const nlohmann::json& obj) {
    std::string text = obj.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    if (text.size() < 2 || text.front() != '{' || text.back() != '}') {
        return std::string();
    }
    text.erase(text.size() - 1);
    text.erase(0, 1);
    return text;
}

static void appendJsonFields(std::string& body, const std::string& fields) {
    if (fields.empty() || body.size() < 2 || body.back() != '}') {
        return;
    }
    body.insert(body.size() - 1, "," + fields);
}

std::string capabilitiesJson(const DeviceContext::Capabilities& caps) {
    nlohmann::json j;
    j["shader_model"] = shaderModelName(caps.shaderModel);
    j["shader_model_value"] = caps.shaderModel;
    j["shader_model_effective"] = shaderModelProfileSuffix(effectiveShaderModel(caps));
    j["mesh_shader_tier"] = caps.meshShaderTier;
    j["work_graphs_tier"] = caps.workGraphsTier;
    j["sampler_feedback_tier"] = caps.samplerFeedbackTier;
    j["raytracing_tier"] = caps.raytracingTier;
    j["shading_rate_tier"] = caps.shadingRateTier;
    j["shading_rate_image_tile_size"] = caps.shadingRateImageTileSize;
    j["additional_shading_rates"] = caps.additionalShadingRates;
    j["resource_binding_tier"] = caps.resourceBindingTier;
    j["enhanced_barriers"] = caps.enhancedBarriers;
    j["gpu_upload_heap"] = caps.gpuUploadHeap;
    j["barycentrics_supported"] = caps.barycentricsSupported;
    j["caps_queried"] = caps.queried;
    j["dxc_available"] = caps.dxcAvailable;
    j["dxc_profile"] = caps.dxcProfile;
    j["dxc_path"] = caps.dxcPath;
    j["dxc_note"] = caps.dxcNote;
    std::string fields = jsonFieldsOf(j);
    const std::string rtx = gCtx.rtx.jsonFragment();
    if (!rtx.empty()) {
        fields += ",";
        fields += rtx;
    }
    return fields;
}

constexpr UINT kAgilitySdkVersion = 619;

struct AgilityAttempt {
    bool requested = false;
    bool applied = false;
    HRESULT factoryHr = E_FAIL;
    HRESULT applyHr = E_FAIL;
    std::wstring dir;
};

AgilityAttempt gAgility;

std::wstring ownModuleDir() {
    HMODULE mod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
                            | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(reinterpret_cast<void*>(&ownModuleDir)), &mod)
        || !mod)
        return {};
    wchar_t path[1024] = {};
    const DWORD n = GetModuleFileNameW(mod, path, sizeof(path) / sizeof(path[0]));
    if (n == 0 || n >= sizeof(path) / sizeof(path[0])) return {};
    const std::wstring full(path, n);
    const size_t slash = full.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring() : full.substr(0, slash + 1);
}

void applyAgilitySdk() {
    if (gAgility.requested) return;
    gAgility.requested = true;
    const std::wstring dir = ownModuleDir();
    if (dir.empty()) {
        dbgLogWarn("agility: cannot resolve MCDR.dll directory - skipped");
        return;
    }
    const std::wstring core = dir + L"D3D12Core.dll";
    if (GetFileAttributesW(core.c_str()) == INVALID_FILE_ATTRIBUTES) {
        dbgLogWarn("agility: %s not found next to MCDR.dll - skipped",
                   backendWideToUtf8(core).c_str());
        return;
    }
    const std::string utf8Dir = backendWideToUtf8(dir);
    HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
    if (!d3d12) d3d12 = LoadLibraryW(L"d3d12.dll");
    if (!d3d12) {
        dbgLogWarn("agility: d3d12.dll unavailable (err=%lu) - skipped", GetLastError());
        return;
    }
    const auto getInterface =
        reinterpret_cast<PFN_D3D12_GET_INTERFACE>(GetProcAddress(d3d12, "D3D12GetInterface"));
    if (!getInterface) {
        dbgLogWarn("agility: D3D12GetInterface missing from d3d12.dll - skipped");
        return;
    }

    ComPtr<ID3D12SDKConfiguration> config;
    HRESULT hr = getInterface(CLSID_D3D12SDKConfiguration, IID_PPV_ARGS(&config));
    if (FAILED(hr) || !config) {
        dbgLogWarn("agility: D3D12GetInterface(CLSID_D3D12SDKConfiguration) hr=0x%08lX - skipped",
                   static_cast<unsigned long>(hr));
        return;
    }
    ComPtr<ID3D12SDKConfiguration1> config1;
    hr = config.As(&config1);
    if (FAILED(hr) || !config1) {
        dbgLogWarn("agility: QI ID3D12SDKConfiguration1 hr=0x%08lX - skipped",
                   static_cast<unsigned long>(hr));
        return;
    }
    ComPtr<ID3D12DeviceFactory> factory;
    gAgility.factoryHr = config1->CreateDeviceFactory(kAgilitySdkVersion, utf8Dir.c_str(),
                                                      IID_PPV_ARGS(&factory));
    if (FAILED(gAgility.factoryHr) || !factory) {
        dbgLogWarn("agility: CreateDeviceFactory(sdk=%u, \"%s\") hr=0x%08lX - skipped",
                   kAgilitySdkVersion, utf8Dir.c_str(),
                   static_cast<unsigned long>(gAgility.factoryHr));
        return;
    }
    gAgility.applyHr = factory->ApplyToGlobalState();
    if (FAILED(gAgility.applyHr)) {
        dbgLogWarn("agility: ApplyToGlobalState hr=0x%08lX - skipped",
                   static_cast<unsigned long>(gAgility.applyHr));
        return;
    }
    gAgility.dir = dir;
    gAgility.applied = true;
    dbgLogInfo("agility: opt-in ok sdk=%u core=%s factory=ok apply=ok",
               kAgilitySdkVersion, utf8Dir.c_str());
}

void logAgilityRuntime(ID3D12Device* device) {
    UINT sdkVersion = 0;
    bool haveConfig = false;
    ComPtr<ID3D12DeviceConfiguration> config;
    if (device && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&config))) && config) {
        sdkVersion = config->GetDesc().SDKVersion;
        haveConfig = true;
    }
    const bool agility = haveConfig && sdkVersion >= kAgilitySdkVersion;
    dbgLogInfo("agility: agility=%s sdk=%u%s requested=%d requestedCoreDir=%s "
               "factory=0x%08lX apply=0x%08lX",
               agility ? "on" : "off", sdkVersion, haveConfig ? "" : "(n/a)",
               gAgility.requested ? 1 : 0,
               gAgility.dir.empty() ? "<none>" : backendWideToUtf8(gAgility.dir).c_str(),
               static_cast<unsigned long>(gAgility.factoryHr),
               static_cast<unsigned long>(gAgility.applyHr));
}

#if MCDR_HAVE_STREAMLINE
namespace {
HMODULE gSlModule = nullptr;
std::wstring gSlDir;
bool gSlInitAttempted = false;
bool gSlRequested = false;
auto gSlInitResult = sl::Result::eErrorInitNotCalled;
PFun_slSetD3DDevice* gSlSetDevice = nullptr;
PFun_slIsFeatureLoaded* gSlIsLoaded = nullptr;

int32_t shutdownStreamline() {
    if (gSlInitResult == sl::Result::eOk) {
        auto shutdown = reinterpret_cast<PFun_slShutdown*>(GetProcAddress(gSlModule, "slShutdown"));
        if (shutdown == nullptr) return 0;
        const sl::Result result = shutdown();
        if (result != sl::Result::eOk) {
            dbgLogError("streamline: slShutdown failed result=0x%X", static_cast<unsigned>(result));
            return 0;
        }
    }
    gSlInitAttempted = false;
    gSlRequested = false;
    gSlInitResult = sl::Result::eErrorInitNotCalled;
    gSlSetDevice = nullptr;
    gSlIsLoaded = nullptr;
    gDlssAvailabilityLogged = false;
    return 1;
}
}

constexpr uint32_t fnv1a32(const char* s, uint32_t h = 2166136261u) {
    return (*s == '\0')
               ? h
               : fnv1a32(s + 1, (h ^ static_cast<uint32_t>(static_cast<unsigned char>(*s))) * 16777619u);
}

bool streamlineRequested() {
    return mcdr_dlss_streamline_requested() != 0;
}

void streamlineInitEarly() {
    if (gSlInitAttempted) return;
    gSlInitAttempted = true;
    gSlRequested = streamlineRequested();
    gSlDir = ownModuleDir();
    if (!gSlRequested || gSlDir.empty()) return;
    const std::wstring dllPath = gSlDir + L"sl.interposer.dll";
    if (gSlModule == nullptr) gSlModule = LoadLibraryW(dllPath.c_str());
    if (gSlModule == nullptr) {
        dbgLogWarn("streamline: %s not found (err=%lu) - skipped", backendWideToUtf8(dllPath).c_str(),
                   GetLastError());
        return;
    }
    auto pInit = reinterpret_cast<PFun_slInit*>(GetProcAddress(gSlModule, "slInit"));
    gSlSetDevice = reinterpret_cast<PFun_slSetD3DDevice*>(GetProcAddress(gSlModule, "slSetD3DDevice"));
    gSlIsLoaded = reinterpret_cast<PFun_slIsFeatureLoaded*>(GetProcAddress(gSlModule, "slIsFeatureLoaded"));
    if (pInit == nullptr || gSlSetDevice == nullptr || gSlIsLoaded == nullptr) {
        dbgLogWarn("streamline: %s is missing expected exports - skipped",
                   backendWideToUtf8(dllPath).c_str());
        return;
    }
    const wchar_t* paths[1] = {gSlDir.c_str()};
    sl::Feature features[4] = {sl::kFeatureDLSS, sl::kFeatureReflex, sl::kFeaturePCL,
                               sl::kFeatureDLSS_G};
    sl::Preferences pref{};
    pref.engine = sl::EngineType::eCustom;
    pref.engineVersion = "1.0.0";
    pref.applicationId = fnv1a32("dxr_mc");
    pref.projectId = "";
    pref.renderAPI = sl::RenderAPI::eD3D12;
    pref.logLevel = sl::LogLevel::eDefault;
    pref.pathsToPlugins = paths;
    pref.numPathsToPlugins = 1;
    pref.featuresToLoad = features;
    pref.numFeaturesToLoad = 4;
    pref.pathToLogsAndData = gSlDir.c_str();
    pref.flags = sl::PreferenceFlags::eDisableCLStateTracking |
                 sl::PreferenceFlags::eDisableDebugText |
                 sl::PreferenceFlags::eUseFrameBasedResourceTagging |
                 sl::PreferenceFlags::eUseDXGIFactoryProxy;
    gSlInitResult = (*pInit)(pref, sl::kSDKVersion);
    dbgLogWarn("streamline: slInit=0x%X (early, before any DXGI/D3D12 call)",
               static_cast<unsigned>(gSlInitResult));
}

void applyStreamline(ID3D12Device* device) {
    if (!gSlInitAttempted) streamlineInitEarly();
    if (!gSlRequested || gSlModule == nullptr || gSlInitResult != sl::Result::eOk) return;
    int slSupport = -1;
    {
        using PFn_IsFeatureSupported = sl::Result (*)(sl::Feature, const sl::AdapterInfo&);
        auto isSupported = reinterpret_cast<PFn_IsFeatureSupported>(
            GetProcAddress(gSlModule, "slIsFeatureSupported"));
        if (isSupported != nullptr && device != nullptr) {
            const LUID luid = device->GetAdapterLuid();
            sl::AdapterInfo info{};
            info.deviceLUID = reinterpret_cast<uint8_t*>(const_cast<LUID*>(&luid));
            info.deviceLUIDSizeInBytes = sizeof(LUID);
            slSupport = static_cast<int>(isSupported(sl::kFeatureDLSS, info));
        }
    }
    const sl::Result deviceResult = (*gSlSetDevice)(device);
    mcdr_reflex_bind_device(deviceResult == sl::Result::eOk ? gSlModule : nullptr);
    bool loaded = false;
    const sl::Result loadResult = (*gSlIsLoaded)(sl::kFeatureDLSS, loaded);
    mcdr_dlss_note_sl_loaded(loaded ? 1 : 0);
    if (!loaded) {
        dbgLogError("Streamline is up but the DLSS plugin did NOT initialize. Look for "
            "'NGXInitValidateSnippets' in sl.log next to MCDR.dll: the installed NGX "
            "runtime is older than the bundled nvngx_dlss.dll. DLSS stays off and "
            "sub-pixel jitter is suppressed, so the image is stable instead of vibrating.");
    }
    dbgLogWarn("streamline: slIsFeatureSupported(DLSS)=%d setDevice=0x%X load=0x%X dlssLoaded=%s", slSupport,
               static_cast<unsigned>(deviceResult), static_cast<unsigned>(loadResult),
               loaded ? "yes" : "no");
}
#endif

void resetDescriptorAllocationState() {
    gNextSampler = 1;
    gNextSrv = 0;
    gNextRtv = 0;
    gNextFrameRtv = 0;
    gNextDsv = 0;
    std::lock_guard<std::mutex> lk(gFreeSlotMutex);
    gFreeSrvSlots.reserve(kSrvHeapSize);
    gFreeSamplerSlots.reserve(kSamplerHeapSize);
    gFreeSrvSlots.clear();
    gFreeSamplerSlots.clear();
    gOrdinaryCbvPages.fill(false);
}

thread_local bool t_deviceInitInProgress = false;

mcdr::Result<void> ensureDevice() {
    streamlineInitEarly();
    applyAgilitySdk();
    loadPixCapturer();
    installCrashHandlerOnce();
    if (gDeviceClosing.load(std::memory_order_acquire)) return mcdr::err("ensureDevice", "Device is closing");
    if (gDeviceReady.load(std::memory_order_acquire))
        return {};
    if (t_deviceInitInProgress) {
        return mcdr::err("ensureDevice", "recursive ensureDevice() during device initialization");
    }
    std::lock_guard<std::mutex> initLock(gDeviceInitMutex);
    if (gDeviceClosing.load(std::memory_order_acquire)) return mcdr::err("ensureDevice", "Device is closing");
    if (gDeviceReady.load(std::memory_order_acquire))
        return {};
    t_deviceInitInProgress = true;
    struct InitInProgressReset {
        ~InitInProgressReset() { t_deviceInitInProgress = false; }
    } initInProgressReset;

    bool debugEnabled = false;
    const char* dbgLayerEnv = std::getenv("DX12_DEBUG_LAYER");
    if (dbgLayerEnv && dbgLayerEnv[0] == '1') {
        if (gAgility.applied) {
            dbgLogWarn("agility: DX12_DEBUG_LAYER ignored - inbox D3D12SDKLayers would not "
                "match the 1.619 core");
        } else {
            ComPtr<ID3D12Debug> debug;
            if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) {
                debug->EnableDebugLayer();
                debugEnabled = true;
            }
        }
    }

    ComPtr<ID3D12Device> device;
    {
        auto selectRes = selectDeviceAdapter();
        bool ok = static_cast<bool>(selectRes);
        std::string selectError = selectRes ? std::string() : selectRes.error().message;
        if (ok) {
            ComPtr<IDXGIAdapter1> chosen = *selectRes;
            const HRESULT hr = createD3D12Device(chosen.Get(), kRequiredFeatureLevel,
                                                 IID_PPV_ARGS(&device));
            if (FAILED(hr)) {
                DXGI_ADAPTER_DESC1 desc{};
                const std::string name = SUCCEEDED(chosen->GetDesc1(&desc))
                                             ? adapterDescName(desc)
                                             : std::string("<unknown>");
                char hrText[16] = {};
                std::snprintf(hrText, sizeof(hrText), "0x%08X", static_cast<unsigned>(hr));
                selectError = "D3D12CreateDevice(12_2) failed on selected adapter '" + name +
                              "' (hr=" + hrText + ")";
                dbgLogError("%s", selectError.c_str());
                ok = false;
            }
        }
        if (!ok && debugEnabled) {
            debugEnabled = false;
            selectError.clear();
            auto selectRes2 = selectDeviceAdapter();
            if (selectRes2) {
                const ComPtr<IDXGIAdapter1> chosen2 = *selectRes2;
                ok = SUCCEEDED(createD3D12Device(chosen2.Get(), kRequiredFeatureLevel,
                    IID_PPV_ARGS(&device)));
            } else {
                ok = false;
                selectError = selectRes2.error().message;
            }
        }
        if (!ok) {
            if (SUCCEEDED(createD3D12Device(nullptr, kRequiredFeatureLevel, IID_PPV_ARGS(&device)))) {
                dbgLogWarn("using the system default adapter after: %s",
                           selectError.c_str());
                ok = true;
            }
        }
        if (!ok) {
            return mcdr::err("ensureDevice",
                             selectError.empty() ? std::string("no D3D12 12_2 adapter") : selectError);
        }
        gCtx.featureLevel = kRequiredFeatureLevel;
    }
    gCtx.device = device;
    gCtx.adapterName = queryAdapterName(device.Get());
    queryDeviceCapabilities(device.Get(), gCtx.caps);
    dbgLogInfo("device ready: %s FL=%s %s", gCtx.adapterName.c_str(),
               featureLevelName(gCtx.featureLevel), capabilitiesText(gCtx.caps).c_str());
    logAgilityRuntime(device.Get());
    applyStreamline(device.Get());
    {
        LUID luid = device->GetAdapterLuid();
        ComPtr<IDXGIFactory4> tmpFactory;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&tmpFactory)))) {
            tmpFactory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&gCtx.adapter));
        }
        wireDlssImpl();
        gCtx.rtx = mcdr::probeRtxSupport(gCtx.adapter.Get());
    }
    notifyDlssDeviceReady();
    if (debugEnabled) {
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(&gCtx.infoQueue)))) {
            gCtx.infoQueue = nullptr;
        }
        if (gCtx.infoQueue) {
            ComPtr<ID3D12InfoQueue1> iq1;
            if (SUCCEEDED(gCtx.infoQueue.As(&iq1)) && iq1) {
                registerDebugMessageCallback(iq1.Get());
            }
        }
    }

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&gCtx.queue)))) {
        return mcdr::err("ensureDevice", "CreateCommandQueue failed");
    }
    gCtx.queueTraceId = allocateGpuQueueTraceId();
    gCtx.queue->GetTimestampFrequency(&gCtx.timestampFrequency);

    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gCtx.queueFence)))) {
        return mcdr::err("ensureDevice", "CreateFence(queue) failed");
    }

    const bool terrainBindless = gCtx.caps.resourceBindingTier >= D3D12_RESOURCE_BINDING_TIER_3 &&
                                 gCtx.caps.shaderModel >= D3D_SHADER_MODEL_6_6;
    if (!createHeap(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                    terrainBindless ? kOrdinaryCbvTableBase + kOrdinaryCbvPages * kOrdinaryCbvsPerPage
                                    : kSrvHeapSize,
                    D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, gCtx.srvHeap)
        ||
        !createHeap(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSrvHeapSize,
                    D3D12_DESCRIPTOR_HEAP_FLAG_NONE, gCtx.srvCpuHeap)
        || !createHeap(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kRtvHeapSize,
                       D3D12_DESCRIPTOR_HEAP_FLAG_NONE, gCtx.rtvHeap)
        ||
        !createHeap(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kFrameRtvHeapSize,
                    D3D12_DESCRIPTOR_HEAP_FLAG_NONE, gCtx.frameRtvHeap)
        || !createHeap(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_DSV, kDsvHeapSize,
                       D3D12_DESCRIPTOR_HEAP_FLAG_NONE, gCtx.dsvHeap)
        || !createHeap(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, kSamplerHeapSize,
                       D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, gCtx.samplerHeap)
        ||
        !createHeap(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kDrawHeapSize,
                    D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, gCtx.drawHeap)) {
        return mcdr::err("ensureDevice", "CreateDescriptorHeap failed");
    }
    gCtx.srvInc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    gCtx.rtvInc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    gCtx.dsvInc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    gCtx.samplerInc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    gCtx.drawInc = gCtx.srvInc;
    {
        D3D12_SAMPLER_DESC defaultSampler{};
        defaultSampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        defaultSampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        defaultSampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        defaultSampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        defaultSampler.MaxAnisotropy = 1;
        defaultSampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        defaultSampler.MaxLOD = D3D12_FLOAT32_MAX;
        frame_calls::createSampler(gCtx.device, &defaultSampler, gCtx.samplerHeap->GetCPUDescriptorHandleForHeapStart());
    }
    if (terrainBindless) {
        gCtx.terrainDescriptors = std::make_shared<TerrainDescriptorPool>();
        gCtx.terrainDescriptors->freeSlots.reserve(TerrainDescriptorPool::capacity);
        gCtx.terrainDescriptors->heap = gCtx.srvHeap;
        if (auto status = mcdr::checkHr(gCtx.srvHeap->GetDevice(IID_PPV_ARGS(&gCtx.terrainDescriptors->deviceIdentity)),
                                        "Terrain heap GetDevice"); !status)
            return status;
        gCtx.terrainDescriptors->stride = gCtx.srvInc;
    }
    resetDescriptorAllocationState();

    {
        D3D12_INDIRECT_ARGUMENT_DESC arg{};
        arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
        D3D12_COMMAND_SIGNATURE_DESC cs{};
        cs.NumArgumentDescs = 1;
        cs.pArgumentDescs = &arg;
        cs.ByteStride =
            20;
        if (FAILED(device->CreateCommandSignature(&cs, nullptr, IID_PPV_ARGS(&gCtx.cmdSigIndexed)))) {
            return mcdr::err("ensureDevice", "CreateCommandSignature(indexed) failed");
        }
        arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
        cs.ByteStride = 16;
        if (FAILED(device->CreateCommandSignature(&cs, nullptr, IID_PPV_ARGS(&gCtx.cmdSigNonIndexed)))) {
            return mcdr::err("ensureDevice", "CreateCommandSignature(non-indexed) failed");
        }
    }
    if (!startDeferredReleaseThread())
        return mcdr::err("ensureDevice", "Deferred release thread creation failed");
    gDeviceReady.store(true, std::memory_order_release);
    return {};
}

void destroyDevice() {
    auto result = destroyDeviceChecked();
    if (!result) dbgLogError("destroyDevice: %s", result.error().message.c_str());
}

mcdr::Result<void> destroyDeviceChecked() {
    {
        std::unique_lock lock(gDeviceInitMutex);
        if (gDeviceClosing.exchange(true)) return mcdr::err("destroyDevice", "Device is closing");
        gPipelineCreationsDrained.wait(lock, [] { return gActivePipelineCreations == 0; });
    }
    struct ClosingGuard {
        ~ClosingGuard() { gDeviceClosing.store(false, std::memory_order_release); }
    } closingGuard;
    dbgLogProgress("destroyDevice stage: enter");
    if (getActiveSurface() != nullptr) return mcdr::err("destroyDevice",
                                                        "A surface still owns device resources");
    {
        std::lock_guard<std::mutex> lock(gRecordingContextsMutex);
        if (!gRecordingContexts.empty()) return mcdr::err("destroyDevice",
                                                          "Command contexts still own device resources");
    }
    if (!waitForRenderThreadSubmit()) return mcdr::err("destroyDevice", "Render submission did not drain");
    if (!destroyAsyncRenderer()) return mcdr::err("destroyDevice", "Present thread did not stop");
    if (auto idle = deviceWaitIdle(); !idle) return std::unexpected<mcdr::Error>(idle.error());
    if (!fgReleaseProviderWithWait(nullptr)) return mcdr::err("destroyDevice",
                                                              "Frame generation teardown is still active");
    if (!srReleaseProvider()) return mcdr::err("destroyDevice", "Reconstruction teardown is still active");
    dbgLogProgress("destroyDevice stage: queue fence wait done");
    if (mcdr_dlss_shutdown_checked() != 1) return
        mcdr::err("destroyDevice", "DLSS teardown did not complete");
    dbgLogProgress("destroyDevice stage: dlss shutdown done");
    gCtx.dlssOutputOverride = nullptr;
    gCtx.dlssOutputOverrideLease.reset();
    // Provider shutdown can enqueue more objects after the first idle signal.
    if (auto idle = deviceWaitIdle(); !idle) return std::unexpected<mcdr::Error>(idle.error());
    if (!drainDeviceRetirement()) return mcdr::err("destroyDevice", "Pending resources still have owners");
    gDeviceReady.store(false, std::memory_order_release);
    gRetirementFence.store(0, std::memory_order_release);
    gClosedListsFence.store(0, std::memory_order_release);
    if (gCtx.queueFenceEvent) CloseHandle(gCtx.queueFenceEvent);
    {
        const std::lock_guard lock(gPostprocessSrvMutex);
        gPostprocessSrvSlots.clear();
    }
    gCtx = DeviceContext{};
    resetDescriptorAllocationState();
    dbgLogProgress("destroyDevice stage: done");
    return {};
}

DeviceContext& deviceContext() { return gCtx; }

uintptr_t getDeviceHandle() { return reinterpret_cast<uintptr_t>(gCtx.device.Get()); }

uintptr_t getQueueHandle() { return reinterpret_cast<uintptr_t>(gCtx.queue.Get()); }

uintptr_t createHiddenWindow(int width, int height) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"Dx12HiddenTest";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    if (!RegisterClassW(&wc)) return 0;
    HWND hwnd = CreateWindowExW(WS_EX_APPWINDOW, L"Dx12HiddenTest", L"DX12 Render Test", WS_POPUP, 0, 0,
                                width, height, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!hwnd) {
        UnregisterClassW(L"Dx12HiddenTest", wc.hInstance);
        return 0;
    }
    ShowWindow(hwnd, SW_HIDE);
    UpdateWindow(hwnd);
    return reinterpret_cast<uintptr_t>(hwnd);
}

void destroyHiddenWindow(uintptr_t hwnd) {
    if (hwnd) {
        DestroyWindow(reinterpret_cast<HWND>(hwnd));
        UnregisterClassW(L"Dx12HiddenTest", GetModuleHandleW(nullptr));
    }
}

mcdr::Result<D3D12_CPU_DESCRIPTOR_HANDLE> allocRtvHandle() {
    if (gNextRtv >= kRtvHeapSize) {
        return mcdr::err("allocRtvHandle", "RTV descriptor heap exhausted");
    }
    D3D12_CPU_DESCRIPTOR_HANDLE h = gCtx.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<SIZE_T>(gNextRtv) * gCtx.rtvInc;
    ++gNextRtv;
    return h;
}

DXGI_FORMAT toDxgiFormat(int gpuFormat) {
    switch (gpuFormat) {
        case 0: return DXGI_FORMAT_R8_UNORM;
        case 1: return DXGI_FORMAT_R8_SNORM;
        case 2: return DXGI_FORMAT_R8G8_UNORM;
        case 3: return DXGI_FORMAT_R8G8_SNORM;
        case 4: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case 5: return DXGI_FORMAT_R8G8B8A8_SNORM;
        case 6: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case 7: return DXGI_FORMAT_R8G8B8A8_SNORM;
        case 8: return DXGI_FORMAT_R16_UNORM;
        case 9: return DXGI_FORMAT_R16_SNORM;
        case 10: return DXGI_FORMAT_R16G16_UNORM;
        case 11: return DXGI_FORMAT_R16G16_SNORM;
        case 12: return DXGI_FORMAT_R16G16B16A16_UNORM;
        case 13: return DXGI_FORMAT_R16G16B16A16_SNORM;
        case 14: return DXGI_FORMAT_R16G16B16A16_UNORM;
        case 15: return DXGI_FORMAT_R16G16B16A16_SNORM;
        case 16: return DXGI_FORMAT_R8_UINT;
        case 17: return DXGI_FORMAT_R8_SINT;
        case 18: return DXGI_FORMAT_R8G8_UINT;
        case 19: return DXGI_FORMAT_R8G8_SINT;
        case 20: return DXGI_FORMAT_R8G8B8A8_UINT;
        case 21: return DXGI_FORMAT_R8G8B8A8_SINT;
        case 22: return DXGI_FORMAT_R8G8B8A8_UINT;
        case 23: return DXGI_FORMAT_R8G8B8A8_SINT;
        case 24: return DXGI_FORMAT_R16_UINT;
        case 25: return DXGI_FORMAT_R16_SINT;
        case 26: return DXGI_FORMAT_R16G16_UINT;
        case 27: return DXGI_FORMAT_R16G16_SINT;
        case 28: return DXGI_FORMAT_R16G16B16A16_UINT;
        case 29: return DXGI_FORMAT_R16G16B16A16_SINT;
        case 30: return DXGI_FORMAT_R16G16B16A16_UINT;
        case 31: return DXGI_FORMAT_R16G16B16A16_SINT;
        case 32: return DXGI_FORMAT_R32_UINT;
        case 33: return DXGI_FORMAT_R32_SINT;
        case 34: return DXGI_FORMAT_R32G32_UINT;
        case 35: return DXGI_FORMAT_R32G32_SINT;
        case 36: return DXGI_FORMAT_R32G32B32A32_UINT;
        case 37: return DXGI_FORMAT_R32G32B32A32_SINT;
        case 38: return DXGI_FORMAT_R32G32B32A32_UINT;
        case 39: return DXGI_FORMAT_R32G32B32A32_SINT;
        case 40: return DXGI_FORMAT_R16_FLOAT;
        case 41: return DXGI_FORMAT_R16G16_FLOAT;
        case 42: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case 43: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case 44: return DXGI_FORMAT_R32_FLOAT;
        case 45: return DXGI_FORMAT_R32G32_FLOAT;
        case 46: return DXGI_FORMAT_R32G32B32_FLOAT;
        case 47: return DXGI_FORMAT_R32G32B32A32_FLOAT;
        case 48: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case 49: return DXGI_FORMAT_R10G10B10A2_UINT;
        case 50: return DXGI_FORMAT_R11G11B10_FLOAT;
        case 51: return DXGI_FORMAT_D32_FLOAT;
        case 52: return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        case 53: return DXGI_FORMAT_D24_UNORM_S8_UINT;
        case 54: return DXGI_FORMAT_D16_UNORM;
        case 55: return DXGI_FORMAT_UNKNOWN;
        default: return DXGI_FORMAT_UNKNOWN;
    }
}

DXGI_FORMAT toDxgiVertexFormat(int gpuFormat) {
    switch (gpuFormat) {
        case 36: return DXGI_FORMAT_R32G32B32_UINT;
        case 37: return DXGI_FORMAT_R32G32B32_SINT;
        case 45: return DXGI_FORMAT_R32G32_FLOAT;
        case 46: return DXGI_FORMAT_R32G32B32_FLOAT;
        default: return toDxgiFormat(gpuFormat);
    }
}

namespace {

bool hasDepthAspect(int fmt) { return fmt == 51 || fmt == 52 || fmt == 53 || fmt == 54; }

D3D12_HEAP_TYPE pickBufferHeapType(int usage) {
    constexpr int mapRead = 1;
    if (usage & kMapWriteUsage) {
        if ((usage & kPackGeometryUsage) || (usage == kTerrainInputUsage && gCtx.terrainDescriptors))
            return gCtx.caps.writeOnlyUploadHeap();
        return D3D12_HEAP_TYPE_UPLOAD;
    }
    if (usage & mapRead) return D3D12_HEAP_TYPE_READBACK;
    return D3D12_HEAP_TYPE_DEFAULT;
}

DXGI_FORMAT typelessDepthFormat(DXGI_FORMAT format) {
    switch (format) {
        case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_TYPELESS;
        case DXGI_FORMAT_D16_UNORM: return DXGI_FORMAT_R16_TYPELESS;
        case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24G8_TYPELESS;
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32G8X24_TYPELESS;
        default: return format;
    }
}

D3D12_RESOURCE_FLAGS textureFlags(int usage, int format) {
    D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE;
    if (usage & 8) {
        flags |= hasDepthAspect(format)
                     ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL
                     : D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    }
    if (usage & 32) {
        flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    }
    return flags;
}

}

mcdr::Result<TextureLayout> describeTexture(const D3D12_RESOURCE_DESC& desc) {
    D3D12_FEATURE_DATA_FORMAT_INFO format{desc.Format, 0};
    if (!gCtx.device || FAILED(gCtx.device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &format,
                                                               sizeof(format))) || !format.PlaneCount)
        return mcdr::err("resourceRange", "Could not query texture plane count");
    const uint16_t layers = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : desc.DepthOrArraySize;
    const uint64_t count = static_cast<uint64_t>(desc.MipLevels) * layers * format.PlaneCount;
    if (!count || count > UINT32_MAX) return mcdr::err("resourceRange", "Invalid texture layout");
    return TextureLayout{desc.Flags, static_cast<uint32_t>(count), desc.MipLevels, layers, format.PlaneCount,
                         desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.SampleDesc.Count == 1};
}

static mcdr::Result<void> createStorageUav(Dx12Object& storage) {
    const auto slot = allocSrvSlot();
    if (!slot) return std::unexpected(slot.error());
    storage.descSlot = *slot;
    const auto offset = static_cast<UINT>(*slot) * gCtx.srvInc;
    auto cpu = gCtx.srvHeap->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += offset;
    storage.gpuHandle = gCtx.srvHeap->GetGPUDescriptorHandleForHeapStart();
    storage.gpuHandle.ptr += offset;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = storage.dxgiFormat;
    const auto desc = storage.resource->GetDesc();
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        uav.Format = DXGI_FORMAT_R32_TYPELESS;
        uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uav.Buffer.NumElements = static_cast<UINT>(storage.size / 4);
        uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    } else if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
        uav.Texture3D.WSize = desc.DepthOrArraySize;
    } else {
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    }
    storage.cpuHandle = gCtx.srvCpuHeap->GetCPUDescriptorHandleForHeapStart();
    storage.cpuHandle.ptr += offset;
    frame_calls::createUnorderedAccessView(gCtx.device, storage.resource.Get(), nullptr, &uav, storage.cpuHandle);
    frame_calls::createUnorderedAccessView(gCtx.device, storage.resource.Get(), nullptr, &uav, cpu);
    return {};
}

mcdr::Result<void*> createTexture(int usage, int format, int width, int height, int depthOrLayers,
                                  int mipLevels, D3D12_RESOURCE_DIMENSION dimension) {
    if (auto d = ensureDevice(); !d) return mcdr::err("createTexture", errorMessage(d.error()));

    DXGI_FORMAT dxgi = toDxgiFormat(format);
    if (dxgi == DXGI_FORMAT_UNKNOWN) {
        return mcdr::err("createTexture",
                         "createTexture: unsupported format ordinal " + std::to_string(format));
    }

    const bool volume = dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    if (volume) {
        const auto extent = [](int value) { return value > 0 && value <= D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION; };
        if (!extent(width) || !extent(height) || !extent(depthOrLayers) || mipLevels != 1 || usage != (32 | 4))
            return mcdr::err("createTexture", "Invalid storage volume extent, mip count or usage");
        if (dxgi != DXGI_FORMAT_R8_UINT && dxgi != DXGI_FORMAT_R16_UINT && dxgi != DXGI_FORMAT_R32_UINT &&
            dxgi != DXGI_FORMAT_R8G8B8A8_UNORM && dxgi != DXGI_FORMAT_R16G16B16A16_FLOAT)
            return mcdr::err("createTexture", "Unsupported storage volume format");
    }
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = dimension;
    desc.Width = std::max(1u, static_cast<UINT>(width));
    desc.Height = std::max(1u, static_cast<UINT>(height));
    desc.DepthOrArraySize = static_cast<UINT16>(std::max(1u, static_cast<UINT>(depthOrLayers)));
    desc.MipLevels = static_cast<UINT16>(std::max(1u, static_cast<UINT>(mipLevels)));
    desc.Format = typelessDepthFormat(dxgi);
    desc.SampleDesc.Count = 1;
    desc.Flags = textureFlags(usage, format);
    if (volume && gCtx.adapter) {
        // NVIDIA clears and dispatches sparse volume UAVs faster with the render-target layout.
        DXGI_ADAPTER_DESC adapter{};
        D3D12_FEATURE_DATA_FORMAT_SUPPORT support{dxgi};
        if (SUCCEEDED(gCtx.adapter->GetDesc(&adapter)) && adapter.VendorId == 0x10de &&
            SUCCEEDED(gCtx.device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) &&
            (support.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET)) {
            desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        }
    }

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;

    auto obj = std::make_unique<Dx12Object>();
    obj->kind = Dx12Object::Kind::Texture;
    obj->usage = usage;
    obj->size = static_cast<long long>(desc.Width) * desc.Height;
    obj->dxgiFormat = dxgi;
    ++gStatTexCreate;
    HRESULT hr = frame_calls::createCommittedResource(gCtx.device, &heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                      D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                      IID_PPV_ARGS(&obj->resource));
    if (FAILED(hr)) {
        std::string text = "CreateCommittedResource(texture): " + formatBackendResult(hr);
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET
            || hr == DXGI_ERROR_DEVICE_HUNG) {
            text += " — " + deviceStatusText();
        }
        return mcdr::err("createTexture", text);
    }
    const auto layout = describeTexture(obj->resource->GetDesc());
    if (!layout) return std::unexpected(layout.error());
    obj->textureLayout = *layout;
    if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) && (volume || desc.DepthOrArraySize == 1)) {
        if (auto result = createStorageUav(*obj); !result) return std::unexpected(result.error());
    }
    ++gLiveTex;
    if (usage & 8) {
        dbgLogInfo("createTexture: RTA handle=%p w=%d h=%d layers=%d mips=%d fmt=%d usage=0x%x",
                   reinterpret_cast<void*>(obj.get()), width, height, depthOrLayers, mipLevels, format,
                   usage);
    }
    if (usage & 16) {
        dbgLogInfo("createTexture: CUBE handle=%p w=%d h=%d layers=%d mips=%d fmt=%d usage=0x%x",
                   reinterpret_cast<void*>(obj.get()), width, height, depthOrLayers, mipLevels, format,
                   usage);
    }
    return obj.release();
}

mcdr::Result<void*> createBuffer(int usage, long long size, BufferPlacement placement) {
    if (auto d = ensureDevice(); !d) return mcdr::err("createBuffer", errorMessage(d.error()));
    if (size <= 0) {
        return mcdr::err("createBuffer", "createBuffer: buffer size must be positive");
    }

    const auto heapType = placement == BufferPlacement::CpuInitializedVertex
                              ? D3D12_HEAP_TYPE_CUSTOM
                              : pickBufferHeapType(usage);

    const bool uavBuffer = (usage & kBufferUavUsage) != 0;
    if (uavBuffer && (heapType != D3D12_HEAP_TYPE_DEFAULT || size % 4 != 0 || size > INT32_MAX ||
                      (usage & kTerrainRawSrvUsage)))
        return mcdr::err("createBuffer", "Invalid storage buffer size or usage");
    const bool terrainRawSrv = gCtx.terrainDescriptors && (usage & kTerrainRawSrvUsage) != 0;

    const UINT64 alignedSize = (static_cast<UINT64>(size) + 255ULL) & ~255ULL;
    if (terrainRawSrv && (heapType == D3D12_HEAP_TYPE_READBACK || alignedSize > UINT32_MAX))
        return mcdr::err("createBuffer", "Invalid terrain raw buffer heap or size");
    if (!uavBuffer) {
        Dx12Object* reused = nullptr;
        if (terrainRawSrv) {
            const std::lock_guard lock(gRetirement.mutex);
            reused = gTerrainPages.take(heapType, alignedSize, usage);
            if (!reused && usage == kCompactVertexUsage && heapType == D3D12_HEAP_TYPE_DEFAULT &&
                (alignedSize == kFirstVertexPageBytes || alignedSize == kVertexPageBytes)) {
                reused = gRetirement.requestPage(gRetirement.compact, alignedSize);
            } else if (!reused && usage == kTerrainInputUsage && heapType == gRetirement.inputs.heap &&
                       alignedSize == kTerrainInputPageBytes) {
                reused = gRetirement.requestPage(gRetirement.inputs, alignedSize);
            }
        } else {
            reused = takePooledBuffer(heapType, alignedSize);
        }
        if (reused) {
            std::unique_ptr<Dx12Object> prior(reused);
            auto next = std::make_unique<Dx12Object>();
            next->resource = std::move(prior->resource);
            next->mappedPtr = std::exchange(prior->mappedPtr, nullptr);
            next->terrainRawSrv = std::move(prior->terrainRawSrv);
            next->bufferCapacity = prior->bufferCapacity;
            next->bufferAddress = prior->bufferAddress;
            next->bufferFlags = prior->bufferFlags;
            next->heapType = heapType;
            next->usage = usage;
            next->size = size;
            const std::lock_guard lock(gLiveBuffersMutex);
            gLiveBuffers.insert(next.get());
            return next.release();
        }
    }

    auto obj = std::make_unique<Dx12Object>();
    obj->kind = Dx12Object::Kind::Buffer;
    obj->usage = usage;
    obj->size = size;
    obj->heapType = heapType;
    obj->bufferCapacity = alignedSize;
    const HRESULT hr = commitBufferStorage(*obj);
    if (FAILED(hr)) {
        std::string text = "CreateCommittedResource(buffer): " + formatBackendResult(hr);
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET
            || hr == DXGI_ERROR_DEVICE_HUNG) {
            text += " — " + deviceStatusText();
        }
        return mcdr::err("createBuffer", text);
    }
    if (terrainRawSrv) {
        auto descriptor = acquireTerrainRawDescriptor(obj->resource.Get(), 0, alignedSize,
                                                      TerrainRawAccess::Read);
        if (!descriptor) return std::unexpected(descriptor.error());
        obj->terrainRawSrv = std::move(*descriptor);
    }
    if (uavBuffer) {
        if (auto result = createStorageUav(*obj); !result) return std::unexpected(result.error());
    }
    ++gLiveBuf;
    accountLiveBuffer(heapType, static_cast<long long>(committedBufferBytes(alignedSize)));
    const std::scoped_lock lock(gLiveBuffersMutex);
    gLiveBuffers.insert(obj.get());
    return obj.release();
}

mcdr::Result<TerrainDescriptor> acquireTerrainRawDescriptor(void* rawResource, uint64_t offset,
                                                            uint64_t bytes, TerrainRawAccess access) {
    auto* resource = static_cast<ID3D12Resource*>(rawResource);
    auto pool = gCtx.terrainDescriptors;
    if (!pool || !resource) return mcdr::err("terrain.descriptor", "Terrain heap or buffer unavailable");
    ComPtr<IUnknown> resourceDevice;
    D3D12_HEAP_PROPERTIES properties{};
    if (auto status = mcdr::checkHr(resource->GetDevice(IID_PPV_ARGS(&resourceDevice)), "Terrain buffer GetDevice"); !status)
        return std::unexpected(std::move(status.error()));
    if (resourceDevice.Get() != pool->deviceIdentity.Get())
        return mcdr::err("terrain.descriptor", "Terrain buffer belongs to a different device");
    if (auto status = mcdr::checkHr(resource->GetHeapProperties(&properties, nullptr), "Terrain buffer GetHeapProperties"); !status)
        return std::unexpected(std::move(status.error()));
    if (properties.Type == D3D12_HEAP_TYPE_READBACK)
        return mcdr::err("terrain.descriptor", "Terrain buffer uses a readback heap");
    const auto desc = resource->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || offset != 0 || bytes != desc.Width ||
        bytes == 0 || bytes % 4 != 0 || bytes > UINT32_MAX ||
        (access == TerrainRawAccess::Read && (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) ||
        (access == TerrainRawAccess::ReadWrite && !(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)))
        return mcdr::err("terrain.descriptor", "Invalid raw backing buffer");
    auto owner = std::make_shared<TerrainDescriptorOwner>();
    owner->pool = pool;
    owner->resource = resource;
    uint64_t generation = 0;
    {
        const std::lock_guard lock(pool->mutex);
        if (pool->generation == UINT64_MAX)
            return mcdr::err("terrain.descriptor", "Terrain descriptor generation exhausted");
        if (!pool->freeSlots.empty()) {
            owner->index = pool->freeSlots.back();
            pool->freeSlots.pop_back();
        } else if (pool->next < pool->capacity) owner->index = kSrvHeapSize + pool->next++;
        else return mcdr::err("terrain.descriptor", "Terrain descriptor heap exhausted");
        generation = ++pool->generation;
    }
    auto cpu = pool->heap->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(owner->index) * pool->stride;
    if (access == TerrainRawAccess::Read) {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R32_TYPELESS;
        srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Buffer.NumElements = static_cast<UINT>(bytes / 4);
        srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        frame_calls::createShaderResourceView(gCtx.device, resource, &srv, cpu);
    } else {
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_R32_TYPELESS;
        uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uav.Buffer.NumElements = static_cast<UINT>(bytes / 4);
        uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        frame_calls::createUnorderedAccessView(gCtx.device, resource, nullptr, &uav, cpu);
    }
    gTerrainDescriptorWrites.fetch_add(1, std::memory_order_relaxed);
    return TerrainDescriptor{owner->index, std::move(owner), generation};
}

mcdr::Result<void> bindTerrainDescriptorHeap(void* rawContext) {
    auto* context = static_cast<CommandContext*>(rawContext);
    if (!context || !context->listOpen || !context->commandList || !gCtx.terrainDescriptors)
        return mcdr::err("terrain.heap", "Terrain heap requires an open recording");
    ID3D12DescriptorHeap* heap = gCtx.terrainDescriptors->heap.Get();
    if (context->terrainDescriptorHeapBound) return {};
    frame_calls::setDescriptorHeaps(context->commandList, 1, &heap);
    context->terrainDescriptorHeapBound = true;
    context->samplerDescriptorHeapBound = false;
    invalidateGraphicsInputBindings(context, false);
    return {};
}

mcdr::Result<void> bindOrdinaryDescriptorHeaps(CommandContext* context) {
    if (!context || !context->listOpen || !context->commandList || !gCtx.srvHeap || !gCtx.samplerHeap)
        return mcdr::err("ordinary.heap", "ordinary heap requires an open recording");
    if (context->samplerDescriptorHeapBound) return {};
    ID3D12DescriptorHeap* heaps[] = {
        gCtx.srvHeap.Get(),
        gCtx.samplerHeap.Get(),
    };
    frame_calls::setDescriptorHeaps(context->commandList, 2, heaps);
    context->terrainDescriptorHeapBound = false;
    context->samplerDescriptorHeapBound = true;
    invalidateGraphicsInputBindings(context, false);
    return {};
}

namespace {

void bindDrawDescriptorHeap(CommandContext* context) {
    ID3D12DescriptorHeap* heap = context->resourceDrawHeap
        ? context->resourceDrawHeap.Get() : gCtx.drawHeap.Get();
    frame_calls::setDescriptorHeaps(context->commandList, 1, &heap);
    context->terrainDescriptorHeapBound = false;
    context->samplerDescriptorHeapBound = false;
}

mcdr::Result<void> bindGraphicsPipelineHeaps(CommandContext* context, const Dx12Pipeline& pipeline) {
    if (pipeline.registeredGraphics || pipeline.ordinaryBindless) {
        return bindOrdinaryDescriptorHeaps(context);
    }
    if (pipeline.terrainLayerSignature) {
        return bindTerrainDescriptorHeap(context);
    }
    if (context->terrainDescriptorHeapBound || context->samplerDescriptorHeapBound) {
        restoreDrawHeap(context);
    }
    return {};
}

}

mcdr::Result<UINT> persistentPostprocessSrv(
    Dx12Object* owner, ID3D12Resource* resource, DXGI_FORMAT format) {
    if (!gCtx.device || !gCtx.srvHeap || !gCtx.srvCpuHeap || !resource) {
        return mcdr::err("persistentPostprocessSrv", "postprocess descriptor heap is unavailable");
    }
    if (owner && owner->kind == Dx12Object::Kind::TextureView && owner->descSlot >= 0 &&
        owner->gpuHandle.ptr) {
        return static_cast<UINT>(owner->descSlot);
    }
    const std::lock_guard lock(gPostprocessSrvMutex);
    if (const auto it = gPostprocessSrvSlots.find(resource); it != gPostprocessSrvSlots.end()) {
        return it->second;
    }
    const auto slot = allocSrvSlot();
    if (!slot) return std::unexpected(slot.error());
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = gCtx.srvCpuHeap->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(*slot) * gCtx.srvInc;
    D3D12_CPU_DESCRIPTOR_HANDLE gpuCpu = gCtx.srvHeap->GetCPUDescriptorHandleForHeapStart();
    gpuCpu.ptr += static_cast<SIZE_T>(*slot) * gCtx.srvInc;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = format;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    const auto desc = resource->GetDesc();
    srv.Texture2D.MipLevels = desc.MipLevels == 0 ? 1 : desc.MipLevels;
    frame_calls::createShaderResourceView(gCtx.device, resource, &srv, cpu);
    frame_calls::createShaderResourceView(gCtx.device, resource, &srv, gpuCpu);
    gPostprocessSrvSlots.emplace(resource, static_cast<UINT>(*slot));
    return static_cast<UINT>(*slot);
}

void releasePersistentPostprocessSrv(ID3D12Resource* resource) {
    if (!resource) return;
    UINT slot = UINT_MAX;
    {
        const std::lock_guard lock(gPostprocessSrvMutex);
        const auto it = gPostprocessSrvSlots.find(resource);
        if (it == gPostprocessSrvSlots.end()) return;
        slot = it->second;
        gPostprocessSrvSlots.erase(it);
    }
    const std::lock_guard lock(gFreeSlotMutex);
    gFreeSrvSlots.push_back(slot);
}

mcdr::Result<UINT> persistentPostprocessSampler() {
    if (!gCtx.device || !gCtx.samplerHeap) {
        return mcdr::err("persistentPostprocessSampler", "postprocess sampler heap is unavailable");
    }
    const std::lock_guard lock(gPostprocessSamplerMutex);
    if (gCtx.postprocessSamplerIndex != UINT_MAX) return gCtx.postprocessSamplerIndex;
    const auto slot = allocSamplerSlot();
    if (!slot) return std::unexpected(slot.error());
    D3D12_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = gCtx.samplerHeap->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(*slot) * gCtx.samplerInc;
    frame_calls::createSampler(gCtx.device, &sampler, cpu);
    gCtx.postprocessSamplerIndex = static_cast<UINT>(*slot);
    return gCtx.postprocessSamplerIndex;
}

uint64_t terrainDescriptorWriteCount() noexcept {
    return gTerrainDescriptorWrites.load(std::memory_order_relaxed);
}

mcdr::Result<void*> createSampler(int addressU, int addressV, int minFilter, int magFilter,
                                  int maxAnisotropy, float maxLod) {
    return createSamplerWithMipBias(addressU, addressV, minFilter, magFilter, maxAnisotropy, maxLod, 0.0f);
}

mcdr::Result<void*> createSamplerWithMipBias(int addressU, int addressV, int minFilter, int magFilter,
                                             int maxAnisotropy, float maxLod, float mipLodBias,
                                             int comparison) {
    if (auto d = ensureDevice(); !d) return mcdr::err("createSampler", errorMessage(d.error()));

    D3D12_SAMPLER_DESC desc{};
    desc.AddressU = (addressU == 0) ? D3D12_TEXTURE_ADDRESS_MODE_WRAP : D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    desc.AddressV = (addressV == 0) ? D3D12_TEXTURE_ADDRESS_MODE_WRAP : D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    desc.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    desc.ComparisonFunc = comparison == 0 ? D3D12_COMPARISON_FUNC_NEVER :
                          static_cast<D3D12_COMPARISON_FUNC>(comparison);
    float bias = mipLodBias;
    if (!(bias >= -16.0f && bias <= 15.99f)) bias = 0.0f;
    desc.MipLODBias = bias;
    desc.MinLOD = 0.0f;
    desc.MaxLOD = maxLod > 0.0f ? maxLod : 16.0f;
    if (comparison != 0) {
        const auto min = minFilter == 1 ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
        const auto mag = magFilter == 1 ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
        desc.Filter = D3D12_ENCODE_BASIC_FILTER(
            min, mag, D3D12_FILTER_TYPE_POINT, D3D12_FILTER_REDUCTION_TYPE_COMPARISON);
    } else if (maxAnisotropy > 1) {
        desc.Filter = D3D12_FILTER_ANISOTROPIC;
        desc.MaxAnisotropy = static_cast<UINT>(maxAnisotropy);
    } else {
        bool linear = (minFilter == 1) || (magFilter == 1);
        desc.Filter = linear ? D3D12_FILTER_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_POINT;
    }

    auto slotRes = allocSamplerSlot();
    if (!slotRes) return mcdr::err("createSampler", errorMessage(slotRes.error()));
    int slot = *slotRes;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = gCtx.samplerHeap->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(slot) * gCtx.samplerInc;
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = gCtx.samplerHeap->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += static_cast<SIZE_T>(slot) * gCtx.samplerInc;

    frame_calls::createSampler(gCtx.device, &desc, cpu);

    auto obj = std::make_unique<Dx12Object>();
    obj->kind = Dx12Object::Kind::Sampler;
    obj->cpuHandle = cpu;
    obj->gpuHandle = gpu;
    obj->descSlot = slot;
    return obj.release();
}

mcdr::Result<void*> createTextureView(Dx12Object* texture, int baseMipLevel, int mipLevels) {
    if (auto d = ensureDevice(); !d) return mcdr::err("createTextureView", errorMessage(d.error()));
    if (!texture || texture->kind != Dx12Object::Kind::Texture || !texture->resource) {
        return mcdr::err("createTextureView", "createTextureView: invalid texture handle");
    }
    const auto textureDesc = texture->resource->GetDesc();
    const auto firstMip = static_cast<UINT>(std::max(0, baseMipLevel));
    const auto mipCount = static_cast<UINT>(std::max(1, mipLevels));
    const bool volume = textureDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    if ((!volume && textureDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) || textureDesc.SampleDesc.Count != 1 ||
        firstMip >= textureDesc.MipLevels || mipCount > textureDesc.MipLevels - firstMip ||
        ((texture->usage & 16) != 0 && textureDesc.DepthOrArraySize < 6)) {
        return mcdr::err("createTextureView", "texture SRV range or dimension is invalid");
    }
    if (!(texture->usage & 4)) {
        dbgLog("createTextureView: texture usage=0x%x lacks TEXTURE_BINDING (fmt=%d) — creating SRV anyway",
               texture->usage, static_cast<int>(texture->dxgiFormat));
    }

    auto slotRes = allocSrvSlot();
    if (!slotRes) return mcdr::err("createTextureView", errorMessage(slotRes.error()));
    int slot = *slotRes;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = gCtx.srvCpuHeap->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(slot) * gCtx.srvInc;
    D3D12_CPU_DESCRIPTOR_HANDLE gpuCpu = gCtx.srvHeap->GetCPUDescriptorHandleForHeapStart();
    gpuCpu.ptr += static_cast<SIZE_T>(slot) * gCtx.srvInc;
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = gCtx.srvHeap->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += static_cast<SIZE_T>(slot) * gCtx.srvInc;

    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    DXGI_FORMAT viewFormat = texture->dxgiFormat;
    switch (viewFormat) {
        case DXGI_FORMAT_D32_FLOAT: viewFormat = DXGI_FORMAT_R32_FLOAT;
            break;
        case DXGI_FORMAT_D16_UNORM: viewFormat = DXGI_FORMAT_R16_UNORM;
            break;
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: viewFormat = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
            break;
        case DXGI_FORMAT_D24_UNORM_S8_UINT: viewFormat = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
            break;
        default: break;
    }
    srv.Format = viewFormat;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if (volume) {
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        srv.Texture3D.MostDetailedMip = firstMip;
        srv.Texture3D.MipLevels = mipCount;
    } else if (texture->usage & 16) {
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
        srv.TextureCube.MipLevels = static_cast<UINT>(std::max(1, mipLevels));
        srv.TextureCube.MostDetailedMip = static_cast<UINT>(std::max(0, baseMipLevel));
        dbgLogInfo("createTextureView: CUBE srv slot=%d fmt=%d mip=%d most=%d layers=%d", slot,
                   static_cast<int>(texture->dxgiFormat), static_cast<int>(srv.TextureCube.MipLevels),
                   static_cast<int>(srv.TextureCube.MostDetailedMip),
                   static_cast<int>(texture->resource->GetDesc().DepthOrArraySize));
    } else {
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Texture2D.MipLevels = static_cast<UINT>(std::max(1, mipLevels));
        srv.Texture2D.MostDetailedMip = static_cast<UINT>(std::max(0, baseMipLevel));
    }
    frame_calls::createShaderResourceView(gCtx.device, texture->resource.Get(), &srv, cpu);
    frame_calls::createShaderResourceView(gCtx.device, texture->resource.Get(), &srv, gpuCpu);

    auto obj = std::make_unique<Dx12Object>();
    obj->kind = Dx12Object::Kind::TextureView;
    obj->cpuHandle = cpu;
    obj->gpuHandle = gpu;
    obj->descSlot = slot;
    obj->sourceTextureLease = retainObjectLease(texture);
    obj->sourceTexture = texture;
    obj->srvDesc = srv;
    obj->hasSrvDesc = true;
    return obj.release();
}

Dx12Object::Dx12Object() : generation(gNextObjectGeneration.fetch_add(1, std::memory_order_relaxed)) {
}

std::shared_ptr<void> retainObjectLease(void* opaqueObject) {
    auto* object = static_cast<Dx12Object*>(opaqueObject);
    if (!object) return {};
    object->recordingReferences.fetch_add(1, std::memory_order_relaxed);
    return std::shared_ptr<void>(object, [](void* retained) {
        static_cast<Dx12Object*>(retained)->recordingReferences.fetch_sub(1, std::memory_order_release);
    });
}

namespace {

template <class Resource>
size_t recordingReferenceSlot(const std::vector<Resource*>& slots, Resource* resource) {
    const auto mask = slots.size() - 1;
    const auto address = std::hash<Resource*>{}(resource);
    size_t index = ((address >> 4) ^ (address >> 12)) & mask;
    while (slots[index] && slots[index] != resource) index = (index + 1) & mask;
    return index;
}

template <class Resource>
bool retainRecordingReference(RecordingReferences<Resource>& references, Resource* resource) {
    size_t index = 0;
    if (!references.slots.empty()) {
        index = recordingReferenceSlot(references.slots, resource);
        if (references.slots[index]) return false;
    }
    if (references.occupied.size() >= references.slots.size() / 2) {
        std::vector<Resource*> larger(std::max(size_t{16}, references.slots.size() * 2));
        references.occupied.reserve(larger.size() / 2);
        for (auto& occupied : references.occupied) {
            auto* retained = references.slots[occupied];
            occupied = recordingReferenceSlot(larger, retained);
            larger[occupied] = retained;
        }
        references.slots.swap(larger);
        index = recordingReferenceSlot(references.slots, resource);
    }
    references.slots[index] = resource;
    references.occupied.push_back(index);
    return true;
}

void releaseRecordingReferences(CommandContext* context, UINT index) {
    auto& cbvPages = context->graphicsCbvPages[index];
    if (!cbvPages.empty()) {
        const std::scoped_lock lock(gFreeSlotMutex);
        for (const auto page : cbvPages) gOrdinaryCbvPages[page] = false;
        cbvPages.clear();
    }
    auto& objects = context->retainedRecordingObjects[index];
    for (const auto slot : objects.occupied) {
        std::exchange(objects.slots[slot], nullptr)->recordingReferences.fetch_sub(
            1, std::memory_order_release);
    }
    objects.occupied.clear();
    auto& pipelines = context->retainedGraphicsPipelines[index];
    frame_calls::record(FrameCall::PipelineReleases, pipelines.occupied.size());
    for (const auto slot : pipelines.occupied) {
        destroyPipeline(std::exchange(pipelines.slots[slot], nullptr));
    }
    pipelines.occupied.clear();
}

}

void retainObjectForRecording(void* opaqueContext, void* opaqueObject) {
    auto* context = static_cast<CommandContext*>(opaqueContext);
    auto* object = static_cast<Dx12Object*>(opaqueObject);
    if (!context || !object || !context->listOpen) return;
    if (retainRecordingReference(context->retainedRecordingObjects[context->currentListSlot], object))
        object->recordingReferences.fetch_add(1, std::memory_order_relaxed);
}

void* recordingContextForCommandList(void* commandList) {
    std::lock_guard<std::mutex> lock(gRecordingContextsMutex);
    const auto found = gRecordingContexts.find(commandList);
    if (found == gRecordingContexts.end()) return nullptr;
    auto* context = found->second;
    return context->listOpen && context->commandList == commandList ? context : nullptr;
}


void destroyObject(Dx12Object* obj) {
    if (!obj) return;
    if (obj->kind == Dx12Object::Kind::Buffer) {
        const std::scoped_lock lock(gLiveBuffersMutex);
        if (!gLiveBuffers.erase(obj)) return;
    }
    if (obj->closeRequested.exchange(true, std::memory_order_acq_rel)) return;
    // The terrain pool owns the backing and its persistent upload mapping until the final release batch.
    const bool pooledUpload = obj->terrainRawSrv.lease && isUploadHeap(obj->heapType);
    if (obj->mappedPtr && !pooledUpload) unmapBuffer(obj);
    DBG_LOG_DEBUG("destroyObject: kind=%d size=%lld", (int)obj->kind, (long long)obj->size);
    const std::lock_guard lock(gRetirement.mutex);
    const auto required = gRetirementFence.load(std::memory_order_acquire) + 1;
    gRetirement.pending.push_back({obj, required});
    gRetirement.pendingCount.store(gRetirement.pending.size(), std::memory_order_relaxed);
}

namespace {
mcdr::Result<uint32_t> resourceSubresourceCount(ID3D12Resource* resource);
}

mcdr::Result<void*> mapBuffer(Dx12Object* buffer, long long offset, long long length, bool read,
                              bool write) {
    if (!buffer || buffer->kind != Dx12Object::Kind::Buffer) {
        return mcdr::err("mapBuffer", "mapBuffer: invalid buffer handle");
    }
    if (read && !(buffer->usage & 1)) {
        return mcdr::err("mapBuffer", "mapBuffer: buffer lacks MAP_READ");
    }
    if (write && !(buffer->usage & 2) && buffer->heapType != D3D12_HEAP_TYPE_CUSTOM) {
        return mcdr::err("mapBuffer", "mapBuffer: buffer lacks MAP_WRITE");
    }
    if (offset < 0 || length < 0 || offset > buffer->size || length > buffer->size - offset) {
        return mcdr::err("mapBuffer", "mapBuffer: range out of bounds");
    }
    if (!isUploadHeap(buffer->heapType) && buffer->heapType != D3D12_HEAP_TYPE_READBACK &&
        buffer->heapType != D3D12_HEAP_TYPE_CUSTOM) {
        return mcdr::err("mapBuffer",
                         "mapBuffer: buffer is not host-visible (use MAP_WRITE/MAP_READ usage)");
    }

    if (!buffer->mappedPtr) {
        void* base = nullptr;
        constexpr D3D12_RANGE noRead{0, 0};
        HRESULT hr = buffer->resource->Map(0, read ? nullptr : &noRead, &base);
        if (FAILED(hr)) {
            return mcdr::err("mapBuffer", "Map: " + formatBackendResult(hr));
        }
        buffer->mappedPtr = base;
    }
    return static_cast<char*>(buffer->mappedPtr) + offset;
}

void unmapBuffer(Dx12Object* buffer) {
    if (!buffer || buffer->kind != Dx12Object::Kind::Buffer) return;
    if (buffer->mappedPtr) {
        buffer->resource->Unmap(0, nullptr);
        buffer->mappedPtr = nullptr;
    }
}

namespace {

UINT blockSizeFor(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_UINT:
        case DXGI_FORMAT_R32G32B32A32_SINT: return 16;
        case DXGI_FORMAT_R32G32B32_TYPELESS:
        case DXGI_FORMAT_R32G32B32_FLOAT:
        case DXGI_FORMAT_R32G32B32_UINT:
        case DXGI_FORMAT_R32G32B32_SINT: return 12;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R16G16B16A16_UINT:
        case DXGI_FORMAT_R16G16B16A16_SNORM:
        case DXGI_FORMAT_R16G16B16A16_SINT:
        case DXGI_FORMAT_R32G32_TYPELESS:
        case DXGI_FORMAT_R32G32_FLOAT:
        case DXGI_FORMAT_R32G32_UINT:
        case DXGI_FORMAT_R32G32_SINT: return 8;
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_R32_UINT:
        case DXGI_FORMAT_R32_SINT:
        case DXGI_FORMAT_D32_FLOAT: return 4;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_UINT:
        case DXGI_FORMAT_R8G8B8A8_SNORM:
        case DXGI_FORMAT_R8G8B8A8_SINT:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_R16G16_TYPELESS:
        case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R16G16_UNORM:
        case DXGI_FORMAT_R16G16_UINT:
        case DXGI_FORMAT_R16G16_SNORM:
        case DXGI_FORMAT_R16G16_SINT:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R11G11B10_FLOAT: return 4;
        case DXGI_FORMAT_R16_FLOAT:
        case DXGI_FORMAT_R16_UNORM:
        case DXGI_FORMAT_R16_UINT:
        case DXGI_FORMAT_R16_SNORM:
        case DXGI_FORMAT_R16_SINT:
        case DXGI_FORMAT_D16_UNORM:
        case DXGI_FORMAT_R8G8_TYPELESS:
        case DXGI_FORMAT_R8G8_UNORM:
        case DXGI_FORMAT_R8G8_UINT:
        case DXGI_FORMAT_R8G8_SNORM:
        case DXGI_FORMAT_R8G8_SINT: return 2;
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return 8;
        case DXGI_FORMAT_R8_UNORM:
        case DXGI_FORMAT_R8_UINT:
        case DXGI_FORMAT_R8_SNORM:
        case DXGI_FORMAT_R8_SINT:
        case DXGI_FORMAT_A8_UNORM: return 1;
        case DXGI_FORMAT_BC1_TYPELESS:
        case DXGI_FORMAT_BC1_UNORM:
        case DXGI_FORMAT_BC1_UNORM_SRGB:
        case DXGI_FORMAT_BC4_TYPELESS:
        case DXGI_FORMAT_BC4_UNORM:
        case DXGI_FORMAT_BC4_SNORM: return 8;
        case DXGI_FORMAT_BC2_TYPELESS:
        case DXGI_FORMAT_BC2_UNORM:
        case DXGI_FORMAT_BC2_UNORM_SRGB:
        case DXGI_FORMAT_BC3_TYPELESS:
        case DXGI_FORMAT_BC3_UNORM:
        case DXGI_FORMAT_BC3_UNORM_SRGB:
        case DXGI_FORMAT_BC5_TYPELESS:
        case DXGI_FORMAT_BC5_UNORM:
        case DXGI_FORMAT_BC5_SNORM:
        case DXGI_FORMAT_BC6H_TYPELESS:
        case DXGI_FORMAT_BC6H_UF16:
        case DXGI_FORMAT_BC6H_SF16:
        case DXGI_FORMAT_BC7_TYPELESS:
        case DXGI_FORMAT_BC7_UNORM:
        case DXGI_FORMAT_BC7_UNORM_SRGB: return 16;
        default: return 4;
    }
}

bool isDepthStencilFormat(DXGI_FORMAT format) {
    return format == DXGI_FORMAT_D16_UNORM || format == DXGI_FORMAT_D24_UNORM_S8_UINT
           || format == DXGI_FORMAT_D32_FLOAT || format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
}

UINT alignedPitch(UINT bytes) {
    return (bytes + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1u)
           & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1u);
}

UINT blockWidthFor(DXGI_FORMAT format) {
    switch (format) {
        case DXGI_FORMAT_BC1_TYPELESS:
        case DXGI_FORMAT_BC1_UNORM:
        case DXGI_FORMAT_BC1_UNORM_SRGB:
        case DXGI_FORMAT_BC2_TYPELESS:
        case DXGI_FORMAT_BC2_UNORM:
        case DXGI_FORMAT_BC2_UNORM_SRGB:
        case DXGI_FORMAT_BC3_TYPELESS:
        case DXGI_FORMAT_BC3_UNORM:
        case DXGI_FORMAT_BC3_UNORM_SRGB:
        case DXGI_FORMAT_BC4_TYPELESS:
        case DXGI_FORMAT_BC4_UNORM:
        case DXGI_FORMAT_BC4_SNORM:
        case DXGI_FORMAT_BC5_TYPELESS:
        case DXGI_FORMAT_BC5_UNORM:
        case DXGI_FORMAT_BC5_SNORM:
        case DXGI_FORMAT_BC6H_TYPELESS:
        case DXGI_FORMAT_BC6H_UF16:
        case DXGI_FORMAT_BC6H_SF16:
        case DXGI_FORMAT_BC7_TYPELESS:
        case DXGI_FORMAT_BC7_UNORM:
        case DXGI_FORMAT_BC7_UNORM_SRGB: return 4;
        default: return 1;
    }
}

UINT64 compactRowBytesFor(DXGI_FORMAT format, UINT width) {
    const UINT blockWidth = blockWidthFor(format);
    return ((static_cast<UINT64>(width) + blockWidth - 1) / blockWidth) * blockSizeFor(format);
}

UINT compactRowsFor(DXGI_FORMAT format, UINT height) {
    const UINT blockHeight = blockWidthFor(format);
    return (height + blockHeight - 1) / blockHeight;
}

mcdr::Result<void> flushAndWait(ID3D12CommandList* list, const char* where) {
    dbgLogInfo("flushAndWait: enter");
    ID3D12CommandList* lists[] = {list};
    frame_calls::executeCommandLists(gCtx.queue, 1, lists);
    ComPtr<ID3D12Fence> fence;
    if (FAILED(gCtx.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        return mcdr::err(where, "CreateFence failed");
    }
    UINT64 fv = 1;
    if (FAILED(gCtx.queue->Signal(fence.Get(), fv))) {
        return mcdr::err(where, "Signal failed");
    }
    HANDLE evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!evt) {
        return mcdr::err(where, "CreateEvent failed");
    }
    while (fence->GetCompletedValue() < fv) {
        fence->SetEventOnCompletion(fv, evt);
        if (WaitForSingleObject(evt, 5000) != WAIT_OBJECT_0) {
            CloseHandle(evt);
            dbgLogError("flushAndWait: TIMEOUT (queue stalled)");
            return mcdr::err(where, "flushAndWait: timed out waiting for queue completion");
        }
    }
    CloseHandle(evt);
    dbgLogInfo("flushAndWait: done");
    return {};
}

}

void invalidateTerrainOcclusion(CommandContext* context, ID3D12Resource* resource) noexcept {
    if (context->occlusionEpochResource == resource) context->occlusionEpochResource = nullptr;
}

bool depthWriteCanRemoveOcclusion(D3D12_DEPTH_WRITE_MASK writes, D3D12_COMPARISON_FUNC comparison) noexcept {
    if (writes == D3D12_DEPTH_WRITE_MASK_ZERO) return false;
    // Reverse-Z comparisons that only retain or increase depth preserve earlier occlusion.
    return comparison != D3D12_COMPARISON_FUNC_GREATER && comparison != D3D12_COMPARISON_FUNC_GREATER_EQUAL &&
           comparison != D3D12_COMPARISON_FUNC_EQUAL && comparison != D3D12_COMPARISON_FUNC_NEVER;
}

void recordDepthAttachmentDraw(CommandContext* context) noexcept {
    if (context->activeDepthTarget &&
        (!context->currentPipeline || context->currentPipeline->depthWriteCanRemoveOcclusion)) {
        invalidateTerrainOcclusion(context, context->activeDepthTarget->resource.Get());
    }
}

uint64_t terrainOcclusionEpoch(CommandContext* context) noexcept {
    if (!context || !context->listOpen || !context->inRenderPass || !context->recordingIdentity ||
        context->recordingFailed.load(std::memory_order_acquire) ||
        context->submissionFailed.load(std::memory_order_acquire) ||
        !context->activeDepthTarget || context->activeDepthTarget->dxgiFormat != DXGI_FORMAT_D32_FLOAT ||
        !context->graphicsDrawState.viewportValid)
        return 0;
    auto* resource = context->activeDepthTarget->resource.Get();
    if (!resource) return 0;
    const auto description = resource->GetDesc();
    const auto viewport = context->graphicsDrawState.viewport;
    if (description.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || description.DepthOrArraySize != 1 ||
        description.MipLevels != 1 || description.SampleDesc.Count != 1 ||
        viewport.TopLeftX != 0 || viewport.TopLeftY != 0 || viewport.MinDepth != 0 || viewport.MaxDepth != 1
        ||
        viewport.Width != static_cast<FLOAT>(description.Width) ||
        viewport.Height != static_cast<FLOAT>(description.Height))
        return 0;
    if (context->occlusionEpochResource != resource) {
        if (context->occlusionEpoch == UINT64_MAX) return 0;
        context->occlusionEpochResource = resource;
        ++context->occlusionEpoch;
    }
    return context->occlusionEpoch;
}

namespace {
// Binding a writable DSV is shared by depth-writing and depth-testing passes.
constexpr auto possibleDepthReplacement = D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_RESOLVE_DEST |
                                          D3D12_RESOURCE_STATE_RENDER_TARGET |
                                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
}

void TransitionBatch::append(ID3D12Resource* resource, UINT subresource, D3D12_RESOURCE_STATES before,
                             D3D12_RESOURCE_STATES after) {
    if (before == after) return;
    context.registeredRangesApplied = false;
    auto& barrier = barriers[count++];
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    barrier.Transition = {resource, subresource, before, after};
    if (count == barriers.size()) flush();
}

void TransitionBatch::orderUav(ID3D12Resource* resource) {
    auto& barrier = barriers[count++];
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    barrier.UAV.pResource = resource;
    if (count == barriers.size()) flush();
}

void TransitionBatch::flush() {
    if (!count) return;
    frame_calls::resourceBarrier(context.commandList, count, barriers.data());
    count = 0;
}

void TransitionBatch::transitionWhole(ID3D12Resource* resource, uint32_t total,
                                      D3D12_RESOURCE_STATES initial, D3D12_RESOURCE_STATES target) {
    auto& uniform = context.resourceState;
    const auto current = uniform.find(resource);
    const auto baseline = current != uniform.end() ? current->second : initial;
    auto split = context.subresourceState.find(resource);
    if (split == context.subresourceState.end()) {
        if (baseline == target) return;
        append(resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, baseline, target);
    } else {
        if (total == 0) {
            const auto actual = resourceSubresourceCount(resource);
            if (!actual) {
                context.submissionFailed.store(true, std::memory_order_release);
                dbgLogError("Resource state reconciliation failed: %s", actual.error().message.c_str());
                return;
            }
            total = *actual;
        }
        for (uint32_t index = 0; index < total; ++index) {
            const auto state = split->second.find(index);
            append(resource, index, state == split->second.end() ? baseline : state->second, target);
        }
        context.subresourceState.erase(split);
    }
    if (current != uniform.end()) current->second = target;
    else uniform.emplace(resource, target);
}

void transitionTo(CommandContext* ctx, ID3D12Resource* resource, D3D12_RESOURCE_STATES initial,
                  D3D12_RESOURCE_STATES target) {
    if (!ctx || !resource) return;
    if ((target & possibleDepthReplacement) != 0) invalidateTerrainOcclusion(ctx, resource);
    TransitionBatch(*ctx).transitionWhole(resource, 0, initial, target);
}

namespace {
mcdr::Result<uint32_t> resourceSubresourceCount(ID3D12Resource* resource) {
    const auto desc = resource->GetDesc();
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) return 1u;
    const auto layout = describeTexture(desc);
    if (!layout) return std::unexpected(layout.error());
    return layout->subresources;
}

}

mcdr::Result<void> TransitionBatch::apply(CommandContext* context, ResourceTransition range,
                                          TransitionBatch* recording) {
    auto& [resource, first, length, total, initialState, targetState] = range;
    if (!context || !context->listOpen || !context->commandList || !resource || !gCtx.device)
        return mcdr::err("resourceRange", "an open recording and resource are required");
    if (total == 0) {
        const auto actual = resourceSubresourceCount(resource);
        if (!actual) return std::unexpected(actual.error());
        total = *actual;
    }
    if (length == 0 || first >= total || length > total - first)
        return mcdr::err("resourceRange", "subresource range is out of bounds");
    const auto initial = static_cast<D3D12_RESOURCE_STATES>(initialState);
    const auto target = static_cast<D3D12_RESOURCE_STATES>(targetState);
    // A caller adopting external states does not record a transition through append().
    if (!recording) context->registeredRangesApplied = false;
    if ((target & possibleDepthReplacement) != 0) invalidateTerrainOcclusion(context, resource);
    auto& uniform = context->resourceState;
    if (first == 0 && length == total) {
        if (recording) recording->transitionWhole(resource, total, initial, target);
        else {
            context->subresourceState.erase(resource);
            uniform[resource] = target;
        }
        return {};
    }
    const auto baseline = uniform.try_emplace(resource, initial).first->second;
    auto& states = context->subresourceState[resource];
    for (uint32_t index = first; index < first + length; ++index) {
        const auto current = states.find(index);
        const auto before = current == states.end() ? baseline : current->second;
        if (before == target) continue;
        if (recording) recording->append(resource, index, before, target);
        if (target == baseline) states.erase(current);
        else states[index] = target;
    }
    if (states.empty()) context->subresourceState.erase(resource);
    return {};
}

mcdr::Result<void> TransitionBatch::transition(const ResourceTransition& range) {
    return apply(&context, range, this);
}

mcdr::Result<void> transitionResourceRange(void* context, void* resource, uint32_t first,
                                           uint32_t count, uint32_t initialState, uint32_t state) {
    if (!context) return mcdr::err("resourceRange", "an open recording is required");
    return TransitionBatch(*static_cast<CommandContext*>(context)).transition(
        {static_cast<ID3D12Resource*>(resource), first, count, 0, initialState, state});
}

mcdr::Result<void> adoptResourceRangeState(void* context, void* resource, uint32_t first,
                                           uint32_t count, uint32_t initialState, uint32_t state) {
    return TransitionBatch::apply(static_cast<CommandContext*>(context),
        {static_cast<ID3D12Resource*>(resource), first, count, 0, initialState, state}, nullptr);
}

uint32_t resourceSubresourceState(void* rawContext, void* rawResource, uint32_t subresource,
                                  uint32_t initialState) {
    auto* context = static_cast<CommandContext*>(rawContext);
    auto* resource = static_cast<ID3D12Resource*>(rawResource);
    if (!context || !resource) return initialState;
    const auto split = context->subresourceState.find(resource);
    if (split != context->subresourceState.end()) {
        const auto state = split->second.find(subresource);
        if (state != split->second.end()) return static_cast<uint32_t>(state->second);
    }
    const auto uniform = context->resourceState.find(resource);
    return uniform == context->resourceState.end() ? initialState : static_cast<uint32_t>(uniform->second);
}

void transitionBufferTo(CommandContext* ctx, Dx12Object* buf, D3D12_RESOURCE_STATES to) {
    if (!buf || !buf->resource) return;
    if (isUploadHeap(buf->heapType) || buf->heapType == D3D12_HEAP_TYPE_READBACK) return;
    transitionTo(ctx, buf->resource.Get(), initialStateFor(buf->heapType), to);
}

void transitionTextureTo(CommandContext* ctx, Dx12Object* tex, D3D12_RESOURCE_STATES to) {
    if (!tex || !tex->resource) return;
    transitionTo(ctx, tex->resource.Get(), D3D12_RESOURCE_STATE_COMMON, to);
}

namespace {

enum class TexturePlanes { Single, All };

mcdr::Result<void> textureSubresourceRanges(std::vector<GraphicsResourceRange>& ranges,
                                            Dx12Object* texture, uint32_t firstMip, uint32_t mipCount,
                                            uint32_t firstLayer,
                                            uint32_t layerCount, uint32_t firstPlane, TexturePlanes selection,
                                            uint32_t state) {
    if (!texture || texture->kind != Dx12Object::Kind::Texture || !texture->resource) {
        return mcdr::err("graphicsRange", "texture resource is invalid");
    }
    const auto& layout = texture->textureLayout;
    const uint32_t layers = layout.layers;
    const uint32_t planes = layout.planes;
    const auto planeCount = selection == TexturePlanes::All ? planes : 1u;
    if (mipCount == 0 || firstMip >= layout.mips || mipCount > layout.mips - firstMip ||
        layerCount == 0 || firstLayer >= layers || layerCount > layers - firstLayer ||
        planeCount == 0 || firstPlane >= planes || planeCount > planes - firstPlane) {
        return mcdr::err("graphicsRange", "texture subresource range is invalid");
    }
    for (uint32_t plane = firstPlane; plane < firstPlane + planeCount; ++plane) {
        for (uint32_t layer = firstLayer; layer < firstLayer + layerCount; ++layer) {
            ranges.push_back({texture, firstMip + layer * layout.mips +
                                       plane * layout.mips * layers,
                              mipCount, state});
        }
    }
    return {};
}

mcdr::Result<void> addAttachmentRanges(CommandContext* context, Dx12Object* texture, int mip,
                                       uint32_t state, bool depth) {
    const auto& layout = texture->textureLayout;
    if (!layout.singleSample2D) {
        return mcdr::err("graphicsRange", "attachment dimension is unsupported");
    }
    return textureSubresourceRanges(context->activeAttachmentRanges, texture,
                                    static_cast<uint32_t>(std::clamp(
                                        mip, 0, static_cast<int>(layout.mips) - 1)), 1,
                                    0, layout.layers, 0,
                                    depth ? TexturePlanes::All : TexturePlanes::Single, state);
}

mcdr::Result<void> transitionAttachmentRanges(CommandContext* context, Dx12Object* only,
                                              bool finish) {
    TransitionBatch batch(*context);
    for (const auto& range : context->activeAttachmentRanges) {
        if (only && range.object != only) continue;
        const auto result = batch.transition({range.object->resource.Get(), range.firstSubresource,
            range.subresourceCount, range.object->textureLayout.subresources, D3D12_RESOURCE_STATE_COMMON,
            finish ? D3D12_RESOURCE_STATE_COMMON : range.state});
        if (!result) return result;
    }
    return {};
}

}

mcdr::Result<void> deviceWaitIdle(Dx12Surface* surface) {
    if (!gCtx.device || !gCtx.queue) {
        return mcdr::err("deviceWaitIdle", "deviceWaitIdle: device not initialized");
    }
    UINT64 fenceValue = 0;
    {
        std::lock_guard<std::mutex> queueLock(gQueueSubmissionMutex);
        const UINT64 completed = gCtx.queueFence->GetCompletedValue();
        if (completed == UINT64_MAX || gCtx.queueFenceValue >= UINT64_MAX - 1) {
            return mcdr::err("deviceWaitIdle", "deviceWaitIdle: device removed or fence exhausted");
        }
        fenceValue = (std::max)(completed, gCtx.queueFenceValue) + 1;
        gCtx.queueFenceValue = fenceValue;
        if (FAILED(gCtx.queue->Signal(gCtx.queueFence.Get(), fenceValue))) {
            return mcdr::err("deviceWaitIdle", "deviceWaitIdle: Signal failed");
        }
        publishRetirementFence(fenceValue);
    }
    if (auto idle = waitForQueueFenceValue(fenceValue, 5'000'000'000ULL); !idle) return idle;
    auto* active = getActiveSurface();
    if (auto idle = waitForPresentationIdle(active); !idle || surface == active) return idle;
    return waitForPresentationIdle(surface);
}

mcdr::Result<void*> createCommandEncoder() {
    if (auto d = ensureDevice(); !d) return mcdr::err("createCommandEncoder", errorMessage(d.error()));
    DBG_LOG_DEBUG("createCommandEncoder: enter");
    auto ctx = std::make_unique<CommandContext>();
    ctx->deviceGeneration = gNextCommandContextGeneration.fetch_add(1, std::memory_order_relaxed);
    for (int i = 0; i < 3; ++i) {
        ++gStatEncoderCreate;
        if (FAILED(gCtx.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
            IID_PPV_ARGS(&ctx->allocators[i])))) {
            return mcdr::err("createCommandEncoder", "createCommandEncoder: CreateCommandAllocator failed");
        }
    }
    for (int i = 0; i < 3; ++i) {
        if (FAILED(gCtx.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ctx->allocators[i].Get(),
            nullptr, IID_PPV_ARGS(&ctx->commandLists[i])))) {
            return mcdr::err("createCommandEncoder", "createCommandEncoder: CreateCommandList failed");
        }
        const HRESULT workGraphInterface = ctx->commandLists[i].As(&ctx->workGraphCommandLists[i]);
        if (FAILED(workGraphInterface) && (workGraphInterface != E_NOINTERFACE ||
                                           gCtx.caps.workGraphsTier >= D3D12_WORK_GRAPHS_TIER_1_0)) {
            return mcdr::err("createCommandEncoder", "Work Graph command list interface is unavailable");
        }
        ctx->commandLists[i]->Close();
    }
    ctx->currentListSlot = 0;
    ctx->commandList = ctx->commandLists[0].Get();
    ctx->workGraphCommandList = ctx->workGraphCommandLists[0].Get();
    if (FAILED(gCtx.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&ctx->fence)))) {
        return mcdr::err("createCommandEncoder", "createCommandEncoder: CreateFence failed");
    }
    ctx->fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!ctx->fenceEvent) {
        return mcdr::err("createCommandEncoder", "createCommandEncoder: CreateEvent failed");
    }
    {
        std::lock_guard<std::mutex> lock(gRecordingContextsMutex);
        for (const auto& list : ctx->commandLists) gRecordingContexts.emplace(list.Get(), ctx.get());
    }
    dbgLogInfo("createCommandEncoder: done ctx=%p", reinterpret_cast<void*>(ctx.get()));
    return ctx.release();
}

int validateCommandContextControl(void* opaqueContext) noexcept {
    auto* context = static_cast<CommandContext*>(opaqueContext);
    if (!context || !context->commandList) return static_cast<int>(CommandContextControlStatus::Invalid);
    if (context->submissionFailed.load()) return static_cast<int>(
        CommandContextControlStatus::SubmissionUnknown);
    if (context->inRenderPass || gAsyncRenderCtx.load(std::memory_order_acquire) == context)
        return static_cast<int>(CommandContextControlStatus::Busy);
    return static_cast<int>(CommandContextControlStatus::Ready);
}

int destroyCommandEncoderChecked(CommandContext* ctx) {
    if (!ctx) return MCDR_COMMAND_DESTROY_INVALID;
    std::lock_guard submissionLock(gAsyncSubmissionMutex);
    if (ctx->submissionFailed.load(std::memory_order_acquire)) return MCDR_COMMAND_DESTROY_SUBMISSION_UNKNOWN;
    if (gAsyncRenderCtx.load(std::memory_order_acquire) == ctx) return MCDR_COMMAND_DESTROY_OWNERSHIP_PENDING;
    if (fgDisplayFrameQueued(ctx) && !waitForPendingPresents(2000))
        return MCDR_COMMAND_DESTROY_OWNERSHIP_PENDING;
    fgAbortDisplayFrame(ctx);
    DBG_LOG_DEBUG("destroyCommandEncoder: enter fenceValue=%llu", (unsigned long long)ctx->fenceValue);
    if (ctx->fenceValue > 0) {
        auto w = waitForFenceValue(ctx, ctx->fenceValue, 5000000000ULL);
        if (!w) {
            dbgLogError("destroyCommandEncoder: wait FAILED: %s", errorMessage(w.error()).c_str());
            return gCtx.device && SUCCEEDED(gCtx.device->GetDeviceRemovedReason())
                       ? MCDR_COMMAND_DESTROY_OWNERSHIP_PENDING
                       : MCDR_COMMAND_DESTROY_SUBMISSION_UNKNOWN;
        }
        publishCompletedGpuListTimings(*ctx, *w);
    }
    if (ctx->listOpen) {
        ctx->listOpen = 0;
        if (gOpenListCount > 0) --gOpenListCount;
        dbgLog("destroyCommandEncoder: openList now=%d", gOpenListCount.load());
        if (gOpenListCount == 0) flushPendingDeletes();
    }
    if (ctx->fenceEvent) CloseHandle(ctx->fenceEvent);
    {
        std::lock_guard<std::mutex> lock(gRecordingContextsMutex);
        for (const auto& list : ctx->commandLists) gRecordingContexts.erase(list.Get());
        if (ctx->terrainDrawContext != UINT_MAX) gTerrainDrawContexts[ctx->terrainDrawContext] = false;
    }
    ctx->commandList = nullptr;
    ctx->workGraphCommandList = nullptr;
    for (auto& list : ctx->commandLists) list.Reset();
    for (auto& list : ctx->workGraphCommandLists) list.Reset();
    if (ctx->recordingDiscarded) ctx->recordingDiscarded->store(true, std::memory_order_release);
    for (UINT slot = 0; slot < std::size(ctx->retainedRecordingObjects); ++slot)
        releaseRecordingReferences(ctx, slot);
    delete ctx;
    dbgLogInfo("destroyCommandEncoder: done ctx=%p", reinterpret_cast<void*>(ctx));
    return MCDR_COMMAND_DESTROY_DESTROYED;
}

void destroyCommandEncoder(CommandContext* ctx) {
    if (!ctx) return;
    const int result = destroyCommandEncoderChecked(ctx);
    if (result != MCDR_COMMAND_DESTROY_DESTROYED)
        dbgLogError("destroyCommandEncoder: retained context, outcome=%d", result);
}

int commandRecordingStatus(void* opaqueContext) noexcept {
    auto* context = static_cast<CommandContext*>(opaqueContext);
    if (!context || !context->commandList) return MCDR_COMMAND_OUTCOME_INVALID;
    if (context->submissionFailed.load(std::memory_order_acquire)) return
        MCDR_COMMAND_OUTCOME_SUBMISSION_UNKNOWN;
    if (gAsyncRenderCtx.load(std::memory_order_acquire) == context) return
        MCDR_COMMAND_OUTCOME_OWNERSHIP_PENDING;
    return context->recordingFailed.load(std::memory_order_acquire)
               ? MCDR_COMMAND_OUTCOME_RECORDING_REJECTED
               : MCDR_COMMAND_OUTCOME_READY;
}

mcdr::Result<void> beginCommandList(CommandContext* ctx) {
    if (!ctx) {
        return mcdr::err("beginCommandList", "beginCommandList: null ctx");
    }
    if (gAsyncRenderCtx.load(std::memory_order_acquire) == ctx || ctx->submissionFailed) {
        return mcdr::err("beginCommandList", "beginCommandList: command ownership remains active");
    }
    if (ctx->listOpen) return {};
    return beginCommandListWithWait(ctx, 0);
}

bool ensureGpuTimingQueries(GpuListTiming& timing) noexcept {
    if (timing.unavailable) return false;
    if (!timing.mapped) {
        const auto count = static_cast<UINT>(timing.slots.size()) * kGpuTimingQueries;
        const D3D12_QUERY_HEAP_DESC queries{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, count, 0};
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC buffer{};
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = count * sizeof(uint64_t);
        buffer.Height = 1;
        buffer.DepthOrArraySize = 1;
        buffer.MipLevels = 1;
        buffer.SampleDesc.Count = 1;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        void* mapped = nullptr;
        if (FAILED(gCtx.device->CreateQueryHeap(&queries, IID_PPV_ARGS(&timing.heap))) ||
            FAILED(frame_calls::createCommittedResource(gCtx.device, &heap, D3D12_HEAP_FLAG_NONE,
                &buffer, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&timing.readback))) ||
            FAILED(timing.readback->Map(0, nullptr, &mapped)) || !mapped) {
            timing.unavailable = true;
            timing.heap.Reset();
            timing.readback.Reset();
            dbgLogDebug("GPU timing: query or readback allocation failed");
            return false;
        }
        timing.mapped = static_cast<const uint64_t*>(mapped);
    }
    return true;
}

namespace {

void beginGpuListTiming(CommandContext& context) {
    const auto generation = gGpuTimingGeneration.load(std::memory_order_relaxed);
    auto& timing = context.gpuTiming;
    auto& sample = timing.slots[context.currentListSlot];
    sample = {};
    if ((generation & 1) == 0 || gCtx.timestampFrequency == 0 || !ensureGpuTimingQueries(timing)) return;
    sample.generation = generation;
    sample.traceRequested = gCtx.queueTraceId && gpuQueueTraceEnabled();
    const auto first = context.currentListSlot * kGpuTimingQueries;
    context.commandList->EndQuery(timing.heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, first + kGpuTimingBegin);
    sample.recorded = 1u << kGpuTimingBegin;
}

void finishGpuListTiming(CommandContext& context) {
    const auto& timing = context.gpuTiming;
    auto& sample = context.gpuTiming.slots[context.currentListSlot];
    if ((!sample.display && !sample.traceRequested) ||
        sample.generation != gGpuTimingGeneration.load(std::memory_order_relaxed)) {
        sample = {};
        return;
    }
    const auto first = context.currentListSlot * kGpuTimingQueries;
    context.commandList->EndQuery(timing.heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, first + kGpuTimingEnd);
    sample.recorded |= 1u << kGpuTimingEnd;
    for (uint32_t query = 0; query < kGpuTimingQueries; ++query) {
        if ((sample.recorded & (1u << query)) == 0) continue;
        context.commandList->ResolveQueryData(timing.heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
            first + query, 1, timing.readback.Get(), (first + query) * sizeof(uint64_t));
    }
}

void publishGpuListTiming(CommandContext& context, UINT slot) {
    auto& timing = context.gpuTiming;
    const auto sample = std::exchange(timing.slots[slot], {});
    if (!sample.tracedQueueFence && !sample.sequence) return;
    const auto* ticks = timing.mapped + slot * kGpuTimingQueries;
    if (sample.tracedQueueFence && gpuQueueTraceEnabled()) {
        GpuDirectMarkers recorded{};
        for (uint32_t query = 0; query < kGpuTimingQueries; ++query) {
            if ((sample.recorded & (1u << query)) != 0) recorded[query] = ticks[query];
        }
        traceGpuDirectTiming(gCtx.queueTraceId, sample.tracedQueueFence, gCtx.timestampFrequency,
            sample.recorded, recorded, sample.terrainCopyBatches, calibrateGpuQueue(gCtx.queue.Get()));
    }
    if (!sample.sequence || sample.generation != gGpuTimingGeneration.load(std::memory_order_relaxed)) return;
    const auto toNanos = [&](uint32_t begin, uint32_t end) -> uint64_t {
        const auto required = (1u << begin) | (1u << end);
        if ((sample.recorded & required) != required) return 0;
        const auto elapsed = ticks[end] - ticks[begin];
        if (elapsed > UINT64_MAX / 2) return 0;
        const auto nanos = static_cast<double>(elapsed) * 1.0e9 / static_cast<double>(gCtx.timestampFrequency);
        return nanos < static_cast<double>(UINT64_MAX) ? static_cast<uint64_t>(nanos) : 0;
    };
    const std::scoped_lock lock(gGpuTimingMutex);
    if (sample.generation != gGpuTimingGeneration.load(std::memory_order_relaxed)) return;
    if (gLatestGpuTimingSequence &&
        (sample.sequence == gLatestGpuTimingSequence || sample.sequence - gLatestGpuTimingSequence > UINT64_MAX / 2)) return;
    gLatestGpuTimingSequence = sample.sequence;
    gLatestGpuTimings[0] = toNanos(kGpuTimingBegin, kGpuTimingEnd);
    for (uint32_t stage = 2; stage < kGpuTimingEnd; ++stage)
        gLatestGpuTimings[stage] = toNanos(stage - 1, stage);
}

void publishCompletedGpuListTimings(CommandContext& context, UINT64 completed) {
    if (completed == UINT64_MAX) return;
    for (UINT slot = 0; slot < std::size(context.slotFence); ++slot) {
        if (context.slotFence[slot] && context.slotFence[slot] <= completed)
            publishGpuListTiming(context, slot);
    }
}

}

bool gpuListTimingTraceEnabled() noexcept {
    return gCtx.queueTraceId && (gGpuTimingGeneration.load(std::memory_order_relaxed) & 1) != 0 &&
           gpuQueueTraceEnabled();
}

void setGpuTimingEnabled(bool enabled) {
    const std::scoped_lock lock(gGpuTimingMutex);
    const auto generation = gGpuTimingGeneration.load(std::memory_order_relaxed);
    if (((generation & 1) != 0) == enabled) return;
    gLatestGpuTimings.fill(0);
    gGpuTimingGeneration.store(generation + 1, std::memory_order_relaxed);
}

void markGpuTiming(CommandContext* context, int32_t stage) {
    if (!context || !context->listOpen ||
        gAsyncRenderCtx.load(std::memory_order_acquire) == context) return;
    auto& timing = context->gpuTiming;
    auto& sample = timing.slots[context->currentListSlot];
    if (!sample.generation || sample.generation != gGpuTimingGeneration.load(std::memory_order_relaxed)) return;
    if (stage < 0) return;
    const auto query = static_cast<uint32_t>(stage);
    if (query <= kGpuTimingBegin || query >= kGpuTimingEnd || (sample.recorded & (1u << query)) != 0) return;
    context->commandList->EndQuery(timing.heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
        context->currentListSlot * kGpuTimingQueries + query);
    sample.recorded |= 1u << query;
}

uint64_t readGpuTimingNs(int32_t stage) {
    if (stage < 0 || static_cast<uint32_t>(stage) >= gLatestGpuTimings.size()) return 0;
    const std::scoped_lock lock(gGpuTimingMutex);
    return std::exchange(gLatestGpuTimings[static_cast<size_t>(stage)], uint64_t{0});
}

namespace {

const char* shadingRateName(int rate) {
    switch (rate) {
        case static_cast<int>(D3D12_SHADING_RATE_1X1): return "1X1";
        case static_cast<int>(D3D12_SHADING_RATE_1X2): return "1X2";
        case static_cast<int>(D3D12_SHADING_RATE_2X1): return "2X1";
        case static_cast<int>(D3D12_SHADING_RATE_2X2): return "2X2";
        case static_cast<int>(D3D12_SHADING_RATE_2X4): return "2X4";
        case static_cast<int>(D3D12_SHADING_RATE_4X2): return "4X2";
        case static_cast<int>(D3D12_SHADING_RATE_4X4): return "4X4";
        default: return "unknown";
    }
}

bool isKnownShadingRate(int rate) {
    switch (rate) {
        case static_cast<int>(D3D12_SHADING_RATE_1X1):
        case static_cast<int>(D3D12_SHADING_RATE_1X2):
        case static_cast<int>(D3D12_SHADING_RATE_2X1):
        case static_cast<int>(D3D12_SHADING_RATE_2X2):
        case static_cast<int>(D3D12_SHADING_RATE_2X4):
        case static_cast<int>(D3D12_SHADING_RATE_4X2):
        case static_cast<int>(D3D12_SHADING_RATE_4X4): return true;
        default: return false;
    }
}

const char* shadingRateUnsupportedReason(int rate) {
    if (!gCtx.caps.shadingRateSupported()) {
        return "the device reports VRS tier 0";
    }
    if (!gCtx.caps.additionalShadingRates &&
        (rate == static_cast<int>(D3D12_SHADING_RATE_2X4) ||
         rate == static_cast<int>(D3D12_SHADING_RATE_4X2) ||
         rate == static_cast<int>(D3D12_SHADING_RATE_4X4))) {
        return "the device reports AdditionalShadingRatesSupported = false";
    }
    return nullptr;
}

const char* shadingRateCombinerName(int combiner) {
    switch (combiner) {
        case static_cast<int>(D3D12_SHADING_RATE_COMBINER_PASSTHROUGH): return "PASSTHROUGH";
        case static_cast<int>(D3D12_SHADING_RATE_COMBINER_OVERRIDE): return "OVERRIDE";
        case static_cast<int>(D3D12_SHADING_RATE_COMBINER_MIN): return "MIN";
        case static_cast<int>(D3D12_SHADING_RATE_COMBINER_MAX): return "MAX";
        case static_cast<int>(D3D12_SHADING_RATE_COMBINER_SUM): return "SUM";
        default: return "unknown";
    }
}

bool issueShadingRate(ID3D12GraphicsCommandList* list, int rate) {
    if (!list || rate < 0) {
        return false;
    }
    if (const char* why = shadingRateUnsupportedReason(rate)) {
        if (!gCtx.shadingRateUnsupportedLogged) {
            gCtx.shadingRateUnsupportedLogged = true;
            dbgLogWarn("VRS: shading rate %s not applied: %s; staying at 1X1", shadingRateName(rate), why);
        }
        return false;
    }
    ComPtr<ID3D12GraphicsCommandList5> list5;
    if (FAILED(list->QueryInterface(IID_PPV_ARGS(&list5))) || !list5) {
        if (!gCtx.shadingRateList5Logged) {
            gCtx.shadingRateList5Logged = true;
            dbgLogWarn("VRS: ID3D12GraphicsCommandList5 unavailable; shading rate %s not applied",
                       shadingRateName(rate));
        }
        return false;
    }
    const D3D12_SHADING_RATE_COMBINER combiners[2] = {
        static_cast<D3D12_SHADING_RATE_COMBINER>(gCtx.shadingRateCombiner0),
        static_cast<D3D12_SHADING_RATE_COMBINER>(gCtx.shadingRateCombiner1)};
    list5->RSSetShadingRate(static_cast<D3D12_SHADING_RATE>(rate), combiners);
    ++gCtx.shadingRateAppliedLists;
    if (gCtx.shadingRateAppliedLists == 1) {
        dbgLogInfo("VRS: shading rate %s applied via RSSetShadingRate (combiners %s/%s)",
                   shadingRateName(rate),
                   shadingRateCombinerName(gCtx.shadingRateCombiner0),
                   shadingRateCombinerName(gCtx.shadingRateCombiner1));
    }
    return true;
}

}

int setShadingRate(int rate) {
    if (rate >= 0 && !isKnownShadingRate(rate)) {
        dbgLogError("VRS: unknown shading rate 0x%X (expected 0x0/0x1/0x4/0x5/0x6/0x9/0xA, or -1 off)",
                    rate);
        return -1;
    }
    if (rate >= 0 && !gCtx.caps.queried) {
        gCtx.requestedShadingRate = rate;
        dbgLogInfo("VRS: shading rate %s requested before the device exists; it will be gated on the first "
                   "scoped draw batch",
                   shadingRateName(rate));
        return 1;
    }
    if (rate >= 0) {
        if (const char* why = shadingRateUnsupportedReason(rate)) {
            dbgLogWarn("VRS: shading rate %s refused: %s; keeping the default 1X1", shadingRateName(rate),
                       why);
            return 0;
        }
    }
    gCtx.requestedShadingRate = (rate < 0) ? -1 : rate;
    gCtx.shadingRateUnsupportedLogged = false;
    if (gCtx.requestedShadingRate < 0) {
        dbgLogInfo("VRS: shading rate control off; device keeps its default 1X1");
        return 1;
    }
    dbgLogInfo("VRS: shading rate %s set (tier=%d imageTileSize=%u additionalRates=%d) — it is the coarse "
               "rate ceiling for the whitelisted draw batches (no longer replayed per list)",
               shadingRateName(rate), static_cast<int>(gCtx.caps.shadingRateTier),
               gCtx.caps.shadingRateImageTileSize, gCtx.caps.additionalShadingRates ? 1 : 0);
    return 1;
}

int setShadingRateNow(CommandContext* ctx, int rate) {
    if (!isKnownShadingRate(rate)) {
        dbgLogError("VRS: setShadingRateNow got unknown rate 0x%X (expected 0x0/0x1/0x4/0x5/0x6/0x9/0xA)",
                    rate);
        return -1;
    }
    if (!ctx || !ctx->commandList || !ctx->listOpen) {
        dbgLogWarn("VRS: setShadingRateNow(%s) without an open command list; ignored", shadingRateName(rate));
        return -2;
    }
    if (!issueShadingRate(ctx->commandList, rate)) return 0;
    ctx->recordedShadingRate = static_cast<D3D12_SHADING_RATE>(rate);
    ctx->recordedShadingCombiners[0] = static_cast<D3D12_SHADING_RATE_COMBINER>(gCtx.shadingRateCombiner0);
    ctx->recordedShadingCombiners[1] = static_cast<D3D12_SHADING_RATE_COMBINER>(gCtx.shadingRateCombiner1);
    return 1;
}

int setShadingRateCombiners(int first, int second) {
    const auto valid = [](int combiner) {
        return combiner >= static_cast<int>(D3D12_SHADING_RATE_COMBINER_PASSTHROUGH) &&
               combiner <= static_cast<int>(D3D12_SHADING_RATE_COMBINER_SUM);
    };
    if (!valid(first) || !valid(second)) {
        dbgLogError("VRS: bad shading-rate combiners %d/%d (expected 0..4, PASSTHROUGH=0 OVERRIDE=1 MIN=2 "
                    "MAX=3 SUM=4)",
                    first, second);
        return -1;
    }
    gCtx.shadingRateCombiner0 = first;
    gCtx.shadingRateCombiner1 = second;
    dbgLogInfo("VRS: combiners set to %s / %s", shadingRateCombinerName(first),
               shadingRateCombinerName(second));
    return 1;
}

mcdr::Result<void> beginCommandListWithWait(CommandContext* ctx, UINT64 waitForValue) {
    if (!ctx) {
        return mcdr::err("beginCommandListWithWait", "beginCommandListWithWait: null ctx");
    }
    if (gAsyncRenderCtx.load(std::memory_order_acquire) == ctx || ctx->submissionFailed) {
        return mcdr::err("beginCommandListWithWait",
                         "beginCommandListWithWait: command ownership remains active");
    }
    if (ctx->listOpen) {
        return mcdr::err("beginCommandListWithWait", "Command list is already open");
    }
    const auto oldest = std::ranges::min_element(ctx->slotFence);
    const auto slot = static_cast<UINT>(oldest - std::begin(ctx->slotFence));
    waitForValue = (std::max)(waitForValue, *oldest);
    if (nativeLogLevel() >= 3) dumpInfoQueueMessages();
    DBG_LOG_DEBUG("beginCommandListWithWait: fenceValue=%llu waitValue=%llu",
                  (unsigned long long)ctx->fenceValue, (unsigned long long)waitForValue);
    const auto completed = waitForFenceValue(ctx, waitForValue, 5'000'000'000ULL);
    if (!completed) {
        dbgLogError("beginCommandListWithWait: %s", errorMessage(completed.error()).c_str());
        return mcdr::err("beginCommandListWithWait", errorMessage(completed.error()));
    }
    ctx->currentListSlot = slot;
    ctx->commandList = ctx->commandLists[slot].Get();
    ctx->workGraphCommandList = ctx->workGraphCommandLists[slot].Get();
    auto recordingDiscarded = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<const void> recordingIdentity = recordingDiscarded;
    ctx->controlIdentity.reset();
    if (std::exchange(ctx->resetAllocatorSlot, UINT_MAX) != slot) {
        const HRESULT reset = ctx->currentAllocator()->Reset();
        if (FAILED(reset)) {
            return mcdr::err("beginCommandListWithWait",
                             "Allocator reset failed: " + formatBackendResult(reset));
        }
    }
    const HRESULT hr = ctx->commandList->Reset(ctx->currentAllocator().Get(), nullptr);
    if (FAILED(hr)) {
        return mcdr::err("beginCommandListWithWait",
                         "beginCommandListWithWait: list Reset " + formatBackendResult(hr));
    }
    if (ctx->recordingDiscarded) ctx->recordingDiscarded->store(true, std::memory_order_release);
    publishCompletedGpuListTimings(*ctx, *completed);
    for (UINT leaseSlot = 0; leaseSlot < std::size(ctx->recordingLeases); ++leaseSlot) {
        if (ctx->slotFence[leaseSlot] <= *completed) {
            ctx->recordingLeases[leaseSlot].clear();
            releaseRecordingReferences(ctx, leaseSlot);
        }
    }
    ctx->recordingIdentity = std::move(recordingIdentity);
    ctx->occlusionEpochResource = nullptr;
    ctx->recordingDiscarded = std::move(recordingDiscarded);
    ctx->recordingFailed.store(false, std::memory_order_release);
    // The slot fence also retires every descriptor table previously written into these heaps.
    const auto& heaps = ctx->descriptorHeaps[slot];
    ctx->resourceDrawHeap = heaps.draw;
    ctx->resourceDrawCapacity = heaps.draw ? heaps.draw->GetDesc().NumDescriptors : 0;
    ctx->resourceComputeHeap = heaps.compute;
    ctx->resourceComputeCapacity = heaps.compute ? heaps.compute->GetDesc().NumDescriptors : 0;
    ctx->resourceComputeNext = 0;
    ctx->listOpen = 1;
    ctx->inRenderPass = 0;
    ctx->activePassRtvs.clear();
    ctx->activePassDsv = {};
    ctx->activeMotionRtv = {};
    ctx->activeMotionTarget = nullptr;
    ctx->rasterMotionSelected = false;
    ctx->activePassBoundColorCount = UINT_MAX;
    ctx->rasterMotionWorldColor = nullptr;
    ctx->rasterMotionWorldDepth = nullptr;
    ctx->rasterMotionTarget = nullptr;
    ctx->rasterMotionLeases.clear();
    ctx->colorTargetsWritten = false;
    ++gOpenListCount;
    ctx->resourceState.clear();
    ctx->subresourceState.clear();
    ctx->drawHeapSlotBase = static_cast<UINT>(ctx->fenceValue % kDrawHeapSections) * kDrawHeapPerFrame;
    ctx->nextDrawSlot = 0;
    ctx->nextTerrainDrawSlot = 0;
    auto& materialPages = ctx->graphicsMaterialPages[slot];
    const auto recording = ++ctx->materialRecording[slot];
    constexpr uint64_t idleRecordings = 120;
    if (!materialPages.empty() && recording - materialPages.back().lastRecording > idleRecordings)
        materialPages.pop_back();
    ctx->nextGraphicsMaterialEntry = 0;
    ctx->orderedIndexedBatchRecorded = false;
    for (UINT index = 0; index < ctx->orderedIndexedArguments.size(); ++index) {
        auto& arguments = ctx->orderedIndexedArguments[index];
        if (arguments && arguments.use_count() == 1 && ctx->fenceValue - arguments->lastUse > idleRecordings) {
            arguments.reset();
            if (index == ctx->lastOrderedIndexedArguments) ctx->lastOrderedIndexedArguments = UINT_MAX;
        }
    }
    ctx->graphicsMaterialTable = 0;
    ctx->graphicsMaterialIndex = 0;
    ctx->graphicsMaterialValid = false;
    ctx->nextGraphicsCbvOffset = kOrdinaryCbvsPerPage;
    ++ctx->drawHeapEpoch;
    gNextFrameRtv = 0;
    gNextDsv = 0;
    ++gFrameViewGeneration;
    ctx->rtvCache.clear();
    ctx->dsvCache.clear();
    ctx->cachedPso = nullptr;
    ctx->currentPipeline = nullptr;
    invalidateGraphicsInputBindings(ctx, true);
    ctx->graphicsDrawState = {};
    ctx->graphicsInputRanges.clear();
    ctx->recordedShadingRate = D3D12_SHADING_RATE_1X1;
    ctx->recordedShadingCombiners[0] = D3D12_SHADING_RATE_COMBINER_PASSTHROUGH;
    ctx->recordedShadingCombiners[1] = D3D12_SHADING_RATE_COMBINER_PASSTHROUGH;
    ctx->shadingRateImageBound = nullptr;
    ctx->activeAttachmentRanges.clear();
    bindDrawDescriptorHeap(ctx);
    beginGpuListTiming(*ctx);
    return {};
}

void restoreDrawHeap(CommandContext* ctx) {
    if (ctx == nullptr || ctx->commandList == nullptr || (!ctx->resourceDrawHeap && !gCtx.drawHeap)) {
        return;
    }
    bindDrawDescriptorHeap(ctx);
    invalidateGraphicsInputBindings(ctx, false);
}

mcdr::Result<void> endCommandList(CommandContext* ctx) {
    if (!ctx) {
        return mcdr::err("endCommandList", "endCommandList: null ctx");
    }
    if (!ctx->listOpen) return {};
    while (!ctx->subresourceState.empty()) {
        auto* resource = ctx->subresourceState.begin()->first;
        const auto baseline = ctx->resourceState.at(resource);
        transitionTo(ctx, resource, baseline, baseline);
        if (ctx->subresourceState.contains(resource))
            return mcdr::err("endCommandList", "could not reconcile subresource states");
    }
    TransitionBatch transitions(*ctx);
    constexpr auto shaderReads = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                 D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    for (const bool reads : {true, false}) {
        for (const auto& [resource, state] : ctx->resourceState) {
            if (((state & shaderReads) != 0) != reads) continue;
            transitions.append(resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, state,
                               D3D12_RESOURCE_STATE_COMMON);
        }
    }
    transitions.flush();
    ctx->resourceState.clear();
    if (ctx->gpuTiming.slots[ctx->currentListSlot].generation != 0) finishGpuListTiming(*ctx);
    HRESULT hr = ctx->commandList->Close();
    if (FAILED(hr)) {
        fgAbortDisplayFrame(ctx);
        dumpInfoQueueMessages();
        return mcdr::err("endCommandList",
                         "endCommandList: Close " + formatBackendResult(hr) + " — " + deviceStatusText());
    }
    ctx->listOpen = 0;
    if (gOpenListCount > 0) --gOpenListCount;
    dbgLogDebug("endCommandList: openList now=%d ctx=%p", gOpenListCount.load(), reinterpret_cast<void*>(ctx));
    return {};
}

mcdr::Result<MemoryBudget> readMemoryBudget() {
    MEMORYSTATUSEX system{};
    system.dwLength = sizeof(system);
    PROCESS_MEMORY_COUNTERS_EX process{};
    process.cb = sizeof(process);
    if (!GlobalMemoryStatusEx(&system) || !GetProcessMemoryInfo(GetCurrentProcess(),
        reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&process), sizeof(process))) {
        return mcdr::err("readMemoryBudget", "Process memory query failed");
    }
    MemoryBudget sample{};
    sample.physicalAvailable = system.ullAvailPhys;
    sample.commitAvailable = system.ullAvailPageFile;
    sample.privateBytes = process.PrivateUsage;
    sample.workingSet = process.WorkingSetSize;
    ComPtr<IDXGIAdapter3> adapter;
    if (!gCtx.adapter || FAILED(gCtx.adapter.As(&adapter)) || !adapter ||
        FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &sample.local)) ||
        FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &sample.nonLocal))) {
        return mcdr::err("readMemoryBudget", "Video memory query failed");
    }
    {
        const std::scoped_lock lock(gRetirement.mutex, gTerrainStatsMutex);
        sample.terrainDefaultIdle = gRetirement.compact.bytes * gRetirement.compact.count;
        sample.terrainUploadIdle = gRetirement.inputs.bytes * gRetirement.inputs.count;
        for (const auto& slot : gTerrainPages.slots) {
            if (!slot.buffer) continue;
            auto& idle = slot.buffer->heapType == D3D12_HEAP_TYPE_UPLOAD
                             ? sample.terrainUploadIdle : sample.terrainDefaultIdle;
            idle += slot.buffer->bufferCapacity;
        }
    }
    sample.gpuUpload = static_cast<uint64_t>(gLiveGpuUploadBytes.load(std::memory_order_relaxed));
    sample.descriptorWrites = terrainDescriptorWriteCount();
    return sample;
}

static void logMemoryClass(uint64_t frame) {
    const auto sample = readMemoryBudget();
    if (!sample) {
        dbgLogWarn("Memory counters unavailable at frame %llu", static_cast<unsigned long long>(frame));
        return;
    }
    TerrainPagePool stats;
    TerrainPageReserve compact{};
    TerrainPageReserve inputs{};
    {
        const std::scoped_lock lock(gRetirement.mutex, gTerrainStatsMutex);
        stats = gTerrainPages;
        compact = gRetirement.compact;
        inputs = gRetirement.inputs;
    }
    dbgLogInfo("buffers: GPU_UPLOAD=%lld MiB CUSTOM=%lld MiB",
               gLiveGpuUploadBytes.load() >> 20, gLiveCustomBytes.load() >> 20);
    dbgLogInfo("compact page reserve: hits=%llu misses=%llu ready=%zu", compact.hits, compact.misses, compact.count);
    dbgLogInfo("input page reserve: hits=%llu misses=%llu ready=%zu", inputs.hits, inputs.misses, inputs.count);
    dbgLogInfo("terrain pool: hits=%llu requests=%llu idleBytes=%llu", stats.hits, stats.requests, stats.bytes);
    dbgLogInfo("terrain pool: pooled=%llu bytes=%llu", stats.pooled.count, stats.pooled.bytes);
    dbgLogInfo("terrain pool: queued=%llu bytes=%llu", stats.queued.count, stats.queued.bytes);
    dbgLogInfo("terrain pool: released=%llu bytes=%llu", stats.released.count, stats.released.bytes);
    dbgLogInfo("frame=%llu private=%llu MiB ws=%llu MiB", frame, sample->privateBytes >> 20,
               sample->workingSet >> 20);
    dbgLogInfo("memory: local=%llu/%llu MiB nonLocal=%llu/%llu MiB",
               sample->local.CurrentUsage >> 20, sample->local.Budget >> 20,
               sample->nonLocal.CurrentUsage >> 20, sample->nonLocal.Budget >> 20);
    dbgLogInfo("resources: textures=%lld buffers=%lld created=%llu pending=%lld",
               static_cast<long long>(gLiveTex.load()), static_cast<long long>(gLiveBuf.load()),
               static_cast<unsigned long long>(gStatBufCreate.load()), static_cast<long long>(pendingDeletesCount()));
    dbgLogInfo("memory: upload=%lld MiB default=%lld MiB readback=%lld MiB",
               static_cast<long long>(gLiveUploadBytes.load() >> 20),
               static_cast<long long>(gLiveDefaultBytes.load() >> 20),
               static_cast<long long>(gLiveReadbackBytes.load() >> 20));
}

namespace {
mcdr::Result<UINT64> submitRecordedCommandList(CommandContext* ctx, GpuDirectSubmitKind kind) {
    const frame_calls::Duration submissionDuration(FrameCall::SubmitNanos);
    if (!ctx) {
        return mcdr::err("submitCommandList", "submitCommandList: null ctx");
    }
    if (ctx->submissionFailed) {
        invalidatePreparedReconstructionHistory();
        fgAbortDisplayFrame(ctx);
        return mcdr::err("submitCommandList", "submitCommandList: previous submission failed");
    }
    if (ctx->recordingFailed.load(std::memory_order_acquire)) {
        invalidatePreparedReconstructionHistory();
        fgAbortDisplayFrame(ctx);
        return mcdr::err("submitCommandList",
                         "submitCommandList: recording failed; discard the command list");
    }
    if (!ctx->listOpen) {
        fgAbortDisplayFrame(ctx);
        dbgLogDebug("submitCommandList: no open list — skip execute (empty frame) ctx=%p",
                    reinterpret_cast<void*>(ctx));
        return ctx->fenceValue;
    }
    if (auto e = endCommandList(ctx); !e) {
        if (gCtx.device && FAILED(gCtx.device->GetDeviceRemovedReason()))
            ctx->submissionFailed.store(true, std::memory_order_release);
        else
            ctx->recordingFailed.store(true, std::memory_order_release);
        invalidatePreparedReconstructionHistory();
        fgAbortDisplayFrame(ctx);
        return mcdr::err("submitCommandList", errorMessage(e.error()));
    }
    UINT64 value = ctx->fenceValue + 1;
    if ((value % 300ULL) == 1) {
        logMemoryClass(value);
    }
    DBG_LOG_DEBUG("submit: ExecuteCommandLists enter (v->%llu)", (unsigned long long)value);
    ID3D12CommandList* lists[] = {ctx->commandList};
    ctx->submissionFailed = true;
    ctx->recordingDiscarded.reset();
    auto& timing = ctx->gpuTiming.slots[ctx->currentListSlot];
    const bool trace = gpuListTimingTraceEnabled();
    const bool traceTiming = trace && timing.traceRequested && (timing.recorded & (1u << kGpuTimingEnd)) != 0;
    const auto calibration = traceTiming ? calibrateGpuQueue(gCtx.queue.Get()) : GpuQueueCalibration{};
    frame_calls::executeCommandLists(gCtx.queue, 1, lists);
    value = ++ctx->fenceValue;
    ctx->slotFence[ctx->currentListSlot] = value;
    DBG_LOG_DEBUG("submit: executed, Signal v=%llu", (unsigned long long)value);
    if (FAILED(gCtx.queue->Signal(ctx->fence.Get(), value))) {
        if (trace) traceGpuDirectSubmit({gCtx.queueTraceId, 0, value, ctx->currentListSlot,
            GpuDirectSubmitStatus::ContextSignalFailed, kind, timing.display}, {});
        invalidatePreparedReconstructionHistory();
        fgAbortDisplayFrame(ctx);
        return mcdr::err("submitCommandList", "submitCommandList: Signal failed");
    }
    {
        UINT64 qv = ++gCtx.queueFenceValue;
        if (FAILED(gCtx.queue->Signal(gCtx.queueFence.Get(), qv))) {
            if (trace) traceGpuDirectSubmit({gCtx.queueTraceId, qv, value, ctx->currentListSlot,
                GpuDirectSubmitStatus::QueueSignalFailed, kind, timing.display}, {});
            invalidatePreparedReconstructionHistory();
            fgAbortDisplayFrame(ctx);
            return mcdr::err("submitCommandList", "submitCommandList: Signal(queue) failed");
        }
        if (trace && qv && qv != UINT64_MAX) {
            if (traceTiming) timing.tracedQueueFence = qv;
            traceGpuDirectSubmit({gCtx.queueTraceId, qv, value, ctx->currentListSlot,
                GpuDirectSubmitStatus::Signalled, kind, timing.display, traceTiming}, calibration);
        }
        publishRetirementFence(qv);
        ctx->lastSubmitQueueFence = qv;
        ctx->prevFenceValue = value;
        dbgLogDebug("renderThread: submitCommandList done ctx=%p value=%llu qf=%llu lastQF=%llu",
                    reinterpret_cast<void*>(ctx), static_cast<unsigned long long>(value),
                    static_cast<unsigned long long>(gCtx.queueFenceValue),
                    static_cast<unsigned long long>(ctx->lastSubmitQueueFence));
    }
    DBG_LOG_DEBUG("submit: done v=%llu qf=%llu", (unsigned long long)value,
                  (unsigned long long)gCtx.queueFenceValue);
    ctx->submissionFailed = false;
    if (timing.display) {
        if (++gNextGpuTimingSequence == 0) ++gNextGpuTimingSequence;
        timing.sequence = gNextGpuTimingSequence;
    }
    fgNoteRecordingSubmitted(ctx, value);
    return value;
}
}

mcdr::Result<UINT64> submitCommandList(CommandContext* ctx) {
    frame_calls::Duration lockTiming(FrameCall::SubmitLockNanos);
    std::lock_guard<std::mutex> queueLock(gQueueSubmissionMutex);
    lockTiming.finish();
    if (!ctx || !ctx->listOpen) return submitRecordedCommandList(ctx, GpuDirectSubmitKind::Regular);
    const auto submitted = submitRecordedCommandList(ctx, GpuDirectSubmitKind::Regular);
    if (!submitted) return submitted;
    auto* surface = getActiveSurface();
    if (surface) {
        const int index = surface->currentImageIndex;
        if (index >= 0 && index < static_cast<int>(kSurfaceBufferCount)) {
            surface->surfaceFences[static_cast<size_t>(index)] = ctx->lastSubmitQueueFence;
        }
    }
    const auto queued = fgQueueDisplayFrame(ctx, *submitted);
    if (!queued) {
        fgAbortDisplayFrame(ctx);
        return mcdr::err("submitCommandList", errorMessage(queued.error()));
    }
    const auto ticket = *queued;
    if (surface && surface->blittedThisFrame.load(std::memory_order_acquire) && ticket.serial != 0)
        surface->frameGenerationTicket = ticket;
    return submitted;
}

int submitCommandListV1(CommandContext* context, uint64_t* submittedFence) {
    if (!submittedFence) return MCDR_COMMAND_OUTCOME_INVALID;
    *submittedFence = 0;
    std::lock_guard submissionLock(gAsyncSubmissionMutex);
    const int status = commandRecordingStatus(context);
    if (status != MCDR_COMMAND_OUTCOME_READY) return status;
    if (!context->listOpen) return MCDR_COMMAND_OUTCOME_READY;
    const auto submitted = submitCommandList(context);
    if (!submitted) {
        dbgLogError("submitCommandListV1: %s", errorMessage(submitted.error()).c_str());
        if (context->recordingFailed.load(std::memory_order_acquire) &&
            !context->submissionFailed.load(std::memory_order_acquire))
            return MCDR_COMMAND_OUTCOME_RECORDING_REJECTED;
        context->submissionFailed.store(true, std::memory_order_release);
        return MCDR_COMMAND_OUTCOME_SUBMISSION_UNKNOWN;
    }
    *submittedFence = *submitted;
    return MCDR_COMMAND_OUTCOME_SUBMITTED;
}

int submitDisplayGuidesAndResume(void* opaqueContext, uint64_t* guideFence) {
    if (guideFence == nullptr) return -1;
    *guideFence = 0;
    auto* ctx = static_cast<CommandContext*>(opaqueContext);
    if (!ctx || !ctx->listOpen || !ctx->commandList || ctx->inRenderPass ||
        ctx->submissionFailed.load() || gAsyncRenderCtx.load(std::memory_order_acquire) == ctx)
        return -1;
    const auto ticket = fgDisplayGuideTicket(ctx);
    if (ticket.serial == 0) return -1;
    const bool colorTargetsWritten = ctx->colorTargetsWritten;
    const auto submitted = [&] {
        std::lock_guard<std::mutex> queueLock(gQueueSubmissionMutex);
        return submitRecordedCommandList(ctx, GpuDirectSubmitKind::DisplayGuides);
    }();
    if (!submitted) return -1;
    *guideFence = *submitted;
    if (auto resumed = beginCommandList(ctx); !resumed) {
        dbgLogError("display guides: recording resume failed: %s", errorMessage(resumed.error()).c_str());
        invalidatePreparedReconstructionHistory();
        fgAbortDisplayFrame(ctx);
        return -1;
    }
    ctx->colorTargetsWritten = colorTargetsWritten;
    if (fgDisplayGuideTicket(ctx) != ticket) {
        invalidatePreparedReconstructionHistory();
        fgAbortDisplayFrame(ctx);
        return -1;
    }
    return 1;
}

mcdr::Result<UINT64> waitForFenceValue(CommandContext* ctx, UINT64 value, UINT64 timeoutNs) {
    const auto completed = waitForContextFenceValue(ctx, value, timeoutNs);
    if (!completed) {
        return std::unexpected(completed.error());
    }
    if (*completed < value) {
        return mcdr::err("waitForContextFenceValue",
                         "waitForContextFenceValue: timed out after " + std::to_string(timeoutNs) + "ns");
    }
    return completed;
}

UINT64 currentFenceValue(CommandContext* ctx) { return ctx ? ctx->fenceValue : 0; }

mcdr::Result<void> waitForQueueFenceValue(UINT64 value, UINT64 timeoutNs) {
    return waitForQueueFenceValue(gCtx.queueFence.Get(), value, timeoutNs);
}

mcdr::Result<void> waitForQueueFenceValue(ID3D12Fence* fence, UINT64 value, UINT64 timeoutNs) {
    if (!fence) {
        return mcdr::err("waitForQueueFenceValue", "waitForQueueFenceValue: queue fence not initialized");
    }
    UINT64 cv = fence->GetCompletedValue();
    if (cv == UINT64_MAX) {
        return mcdr::err("waitForQueueFenceValue", "waitForQueueFenceValue: device removed");
    }
    dbgLogDebug("waitQFence: value=%llu completed=%llu", static_cast<unsigned long long>(value),
                static_cast<unsigned long long>(cv));
    if (cv >= value) return {};
    if (timeoutNs == 0) {
        return mcdr::err("waitForQueueFenceValue", "waitForQueueFenceValue: timed out after 0ns");
    }
    thread_local HANDLE t_queueFenceEvent = nullptr;
    if (!t_queueFenceEvent) {
        t_queueFenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!t_queueFenceEvent) {
            return mcdr::err("waitForQueueFenceValue", "waitForQueueFenceValue: CreateEvent failed");
        }
    }
    UINT64 ms64 = timeoutNs / 1000000ULL + (timeoutNs % 1000000ULL != 0);
    DWORD ms = ms64 > 0xFFFFFFF0ULL ? 0xFFFFFFF0ULL : static_cast<DWORD>(ms64);
    const ULONGLONG waitStarted = GetTickCount64();
    for (;;) {
        HRESULT hr = fence->SetEventOnCompletion(value, t_queueFenceEvent);
        if (FAILED(hr)) {
            return mcdr::err("waitForQueueFenceValue",
                             "waitForQueueFenceValue: SetEventOnCompletion " + formatBackendResult(hr));
        }
        const ULONGLONG elapsed = GetTickCount64() - waitStarted;
        DWORD remaining = elapsed >= ms ? 0 : ms - static_cast<DWORD>(elapsed);
        frame_calls::Duration timing(FrameCall::QueueFenceWaitNanos);
        DWORD wr = WaitForSingleObject(t_queueFenceEvent, remaining);
        timing.finish();
        cv = fence->GetCompletedValue();
        if (cv == UINT64_MAX) {
            return mcdr::err("waitForQueueFenceValue", "waitForQueueFenceValue: device removed");
        }
        if (cv >= value) {
            DBG_LOG_DEBUG("waitQFence: OK value=%llu", (unsigned long long)value);
            return {};
        }
        if (wr != WAIT_OBJECT_0 || GetTickCount64() - waitStarted >= ms) {
            dbgLogError("waitQFence: TIMEOUT value=%llu completed=%llu",
                        static_cast<unsigned long long>(value),
                        static_cast<unsigned long long>(fence->GetCompletedValue()));
            return mcdr::err("waitForQueueFenceValue",
                             "waitForQueueFenceValue: timed out after " + std::to_string(timeoutNs) + "ns");
        }
    }
}

mcdr::Result<UINT64> waitForContextFenceValue(CommandContext* ctx, UINT64 value, UINT64 timeoutNs) {
    if (!ctx || !ctx->fence) {
        return mcdr::err("waitForContextFenceValue", "waitForContextFenceValue: null ctx or fence");
    }
    UINT64 cv = ctx->fence->GetCompletedValue();
    if (cv == UINT64_MAX || ctx->submissionFailed) {
        return mcdr::err("waitForContextFenceValue",
                         "waitForContextFenceValue: submission failed or device removed");
    }
    if (cv >= value || timeoutNs == 0) return cv;
    dbgLogDebug("waitCtxFence: value=%llu completed=%llu", static_cast<unsigned long long>(value),
                static_cast<unsigned long long>(cv));
    thread_local HANDLE t_ctxFenceEvent = nullptr;
    if (!t_ctxFenceEvent) {
        t_ctxFenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!t_ctxFenceEvent) {
            return mcdr::err("waitForContextFenceValue", "waitForContextFenceValue: CreateEvent failed");
        }
    }
    UINT64 ms64 = timeoutNs / 1000000ULL + (timeoutNs % 1000000ULL != 0);
    DWORD ms = ms64 > 0xFFFFFFF0ULL ? 0xFFFFFFF0ULL : static_cast<DWORD>(ms64);
    const ULONGLONG waitStarted = GetTickCount64();
    for (;;) {
        HRESULT hr = ctx->fence->SetEventOnCompletion(value, t_ctxFenceEvent);
        if (FAILED(hr)) {
            return mcdr::err("waitForContextFenceValue",
                             "waitForContextFenceValue: SetEventOnCompletion " + formatBackendResult(hr));
        }
        const ULONGLONG elapsed = GetTickCount64() - waitStarted;
        DWORD remaining = elapsed >= ms ? 0 : ms - static_cast<DWORD>(elapsed);
        frame_calls::Duration timing(FrameCall::ContextFenceWaitNanos);
        DWORD wr = WaitForSingleObject(t_ctxFenceEvent, remaining);
        if (wr == WAIT_FAILED) {
            const HRESULT waitError = HRESULT_FROM_WIN32(GetLastError());
            return mcdr::err("waitForContextFenceValue",
                             "waitForContextFenceValue: WaitForSingleObject " +
                             formatBackendResult(waitError));
        }
        timing.finish();
        cv = ctx->fence->GetCompletedValue();
        if (cv == UINT64_MAX) {
            return mcdr::err("waitForContextFenceValue", "waitForContextFenceValue: device removed");
        }
        if (cv >= value) {
            DBG_LOG_DEBUG("waitCtxFence: OK value=%llu", (unsigned long long)value);
            return cv;
        }
        if (wr != WAIT_OBJECT_0 || GetTickCount64() - waitStarted >= ms) {
            dbgLogError("waitCtxFence: Timeout (value=%llu, completed=%llu)",
                        static_cast<unsigned long long>(value),
                        static_cast<unsigned long long>(cv));
            return cv;
        }
    }
}

UINT64 currentQueueFenceValue() { return gCtx.queueFenceValue; }

static mcdr::Result<void> resolveQuery(QueryPool* pool, int start, int count, long long* out) {
    if (!pool) {
        return mcdr::err("resolveQuery", "resolveQuery: null pool");
    }
    if (start < 0 || count <= 0 || start + count > pool->size) {
        return mcdr::err("resolveQuery", "resolveQuery: invalid range");
    }
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    if (FAILED(gCtx.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)))
        || FAILED(gCtx.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
            IID_PPV_ARGS(&list)))) {
        return mcdr::err("resolveQuery", "resolveQuery: create command list failed");
    }
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = static_cast<UINT64>(count) * sizeof(long long);
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> readback;
    if (FAILED(d3d12_mc::frame_calls::createCommittedResource(gCtx.device, &heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
        IID_PPV_ARGS(&readback)))) {
        return mcdr::err("resolveQuery", "resolveQuery: readback alloc failed");
    }
    list->ResolveQueryData(pool->heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, static_cast<UINT>(start),
                           static_cast<UINT>(count), readback.Get(), 0);
    list->Close();
    if (auto f = flushAndWait(list.Get(), "resolveQuery"); !f) {
        return mcdr::err("resolveQuery", errorMessage(f.error()));
    }
    void* p = nullptr;
    readback->Map(0, nullptr, &p);
    memcpy(out, p, static_cast<size_t>(count) * sizeof(long long));
    readback->Unmap(0, nullptr);
    return {};
}

mcdr::Result<long long> getTimestampNow(CommandContext* ctx) {
    (void)ctx;
    if (auto d = ensureDevice(); !d) return mcdr::err("getTimestampNow", errorMessage(d.error()));
    auto poolRes = createQueryPool(1);
    if (!poolRes) return mcdr::err("getTimestampNow", errorMessage(poolRes.error()));
    auto pool = static_cast<QueryPool*>(*poolRes);
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    if (FAILED(gCtx.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)))
        || FAILED(gCtx.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
            IID_PPV_ARGS(&list)))) {
        destroyQueryPool(pool);
        return mcdr::err("getTimestampNow", "getTimestampNow: create command list failed");
    }
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = sizeof(long long);
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> readback;
    if (FAILED(d3d12_mc::frame_calls::createCommittedResource(gCtx.device, &heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
        IID_PPV_ARGS(&readback)))) {
        destroyQueryPool(pool);
        return mcdr::err("getTimestampNow", "getTimestampNow: readback alloc failed");
    }
    list->EndQuery(pool->heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
    list->ResolveQueryData(pool->heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 1, readback.Get(), 0);
    list->Close();
    if (auto f = flushAndWait(list.Get(), "getTimestampNow"); !f) {
        destroyQueryPool(pool);
        return mcdr::err("getTimestampNow", errorMessage(f.error()));
    }
    long long ts = 0;
    void* p = nullptr;
    readback->Map(0, nullptr, &p);
    memcpy(&ts, p, sizeof(ts));
    readback->Unmap(0, nullptr);
    destroyQueryPool(pool);
    return ts;
}

namespace {

bool bufferContainsRange(const Dx12Object& buffer, int64_t offset, int64_t size) {
    return offset >= 0 && offset <= buffer.size && size >= 0 && size <= buffer.size - offset;
}

void recordBufferCopy(CommandContext* ctx, Dx12Object* src, Dx12Object* dst,
                      const mcdr_buffer_copy_region& region) {
    transitionBufferTo(ctx, src, D3D12_RESOURCE_STATE_COPY_SOURCE);
    transitionBufferTo(ctx, dst, D3D12_RESOURCE_STATE_COPY_DEST);
    ctx->commandList->CopyBufferRegion(dst->resource.Get(), static_cast<UINT64>(region.dstOffset),
                                       src->resource.Get(), static_cast<UINT64>(region.srcOffset),
                                       static_cast<UINT64>(region.size));
}

}

mcdr::Result<void> copyBufferToBuffer(CommandContext* ctx, Dx12Object* src, long long srcOffset,
                                      Dx12Object* dst, long long dstOffset, long long size) {
    if (!ctx || !ctx->listOpen) {
        return mcdr::err("copyBufferToBuffer", "copyBufferToBuffer: no open command list");
    }
    if (!src || !dst || src->kind != Dx12Object::Kind::Buffer || dst->kind != Dx12Object::Kind::Buffer) {
        return mcdr::err("copyBufferToBuffer", "copyBufferToBuffer: invalid buffer handle");
    }
    if (!bufferContainsRange(*src, srcOffset, size) || !bufferContainsRange(*dst, dstOffset, size)) {
        return mcdr::err("copyBufferToBuffer", "copyBufferToBuffer: range out of bounds");
    }
    retainObjectForRecording(ctx, src);
    retainObjectForRecording(ctx, dst);
    recordBufferCopy(ctx, src, dst, {0, srcOffset, 0, dstOffset, size});
    return {};
}

mcdr::Result<void> copyBufferBatch(void* context, const void* regions, int32_t count) {
    constexpr auto operation = "copyBufferBatch";
    auto* ctx = static_cast<CommandContext*>(context);
    if (count < 0 || (count > 0 && (!regions ||
        reinterpret_cast<uintptr_t>(regions) % alignof(mcdr_buffer_copy_region) != 0))) {
        return mcdr::err(operation, "Invalid buffer copy array");
    }
    {
        const std::scoped_lock lock(gRecordingContextsMutex);
        const bool contextLive = std::ranges::any_of(gRecordingContexts, [ctx](const auto& entry) {
            return entry.second == ctx;
        });
        if (!contextLive || !ctx->listOpen || !ctx->commandList || !ctx->recordingIdentity ||
            ctx->submissionFailed.load(std::memory_order_acquire) ||
            ctx->recordingFailed.load(std::memory_order_acquire) ||
            gAsyncRenderCtx.load(std::memory_order_acquire) == ctx) {
            return mcdr::err(operation, "No writable command recording");
        }
    }
    const auto copies = std::span(static_cast<const mcdr_buffer_copy_region*>(regions),
                                  static_cast<size_t>(count));
    bool hasCopies = false;
    {
        const std::scoped_lock lock(gLiveBuffersMutex);
        for (const auto& region : copies) {
            const auto src = reinterpret_cast<Dx12Object*>(region.srcHandle);
            const auto dst = reinterpret_cast<Dx12Object*>(region.dstHandle);
            if (!gLiveBuffers.contains(src) || !gLiveBuffers.contains(dst)) {
                return mcdr::err(operation, "Invalid buffer copy handle");
            }
            if (!bufferContainsRange(*src, region.srcOffset, region.size) ||
                !bufferContainsRange(*dst, region.dstOffset, region.size)) {
                return mcdr::err(operation, "Buffer copy range out of bounds");
            }
            if (region.size > 0 && (src->resource.Get() == dst->resource.Get() ||
                src->heapType == D3D12_HEAP_TYPE_READBACK || isUploadHeap(dst->heapType))) {
                return mcdr::err(operation, "Invalid buffer copy source or destination");
            }
        }
        for (const auto& region : copies) {
            if (region.size == 0) continue;
            hasCopies = true;
            retainObjectForRecording(ctx, reinterpret_cast<Dx12Object*>(region.srcHandle));
            retainObjectForRecording(ctx, reinterpret_cast<Dx12Object*>(region.dstHandle));
        }
    }
    auto& timing = ctx->gpuTiming;
    auto& sample = timing.slots[ctx->currentListSlot];
    const bool timeTerrainCopy = hasCopies && sample.traceRequested && ++sample.terrainCopyBatches == 1;
    const auto first = ctx->currentListSlot * kGpuTimingQueries;
    if (timeTerrainCopy) {
        ctx->commandList->EndQuery(timing.heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, first + kGpuTimingTerrainCopyBegin);
    }
    for (const auto& region : copies) {
        if (region.size == 0) continue;
        recordBufferCopy(ctx, reinterpret_cast<Dx12Object*>(region.srcHandle),
                         reinterpret_cast<Dx12Object*>(region.dstHandle), region);
    }
    if (timeTerrainCopy) {
        ctx->commandList->EndQuery(timing.heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, first + kGpuTimingTerrainCopyEnd);
        sample.recorded |= (1u << kGpuTimingTerrainCopyBegin) | (1u << kGpuTimingTerrainCopyEnd);
    }
    return {};
}

static D3D12_RENDER_TARGET_VIEW_DESC makeRtvDesc(Dx12Object* tex, int mip) {
    D3D12_RENDER_TARGET_VIEW_DESC d{};
    d.Format = tex->dxgiFormat;
    auto rd = tex->resource->GetDesc();
    int mips = rd.MipLevels;
    UINT mipU = static_cast<UINT>(std::max(0, std::min(mip, mips - 1)));
    if (rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && rd.DepthOrArraySize > 1) {
        d.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
        d.Texture2DArray.MipSlice = mipU;
        d.Texture2DArray.FirstArraySlice = 0;
        d.Texture2DArray.ArraySize = rd.DepthOrArraySize;
        d.Texture2DArray.PlaneSlice = 0;
    } else {
        d.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        d.Texture2D.MipSlice = mipU;
        d.Texture2D.PlaneSlice = 0;
    }
    return d;
}

static D3D12_DEPTH_STENCIL_VIEW_DESC makeDsvDesc(Dx12Object* tex, int mip) {
    D3D12_DEPTH_STENCIL_VIEW_DESC d{};
    d.Format = tex->dxgiFormat;
    auto rd = tex->resource->GetDesc();
    int mips = rd.MipLevels;
    UINT mipU = static_cast<UINT>(std::max(0, std::min(mip, mips - 1)));
    if (rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && rd.DepthOrArraySize > 1) {
        d.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
        d.Texture2DArray.MipSlice = mipU;
        d.Texture2DArray.FirstArraySlice = 0;
        d.Texture2DArray.ArraySize = rd.DepthOrArraySize;
    } else {
        d.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        d.Texture2D.MipSlice = mipU;
    }
    return d;
}

static D3D12_CLEAR_FLAGS depthClearFlags(DXGI_FORMAT format) {
    if (format == DXGI_FORMAT_D32_FLOAT || format == DXGI_FORMAT_D16_UNORM) return D3D12_CLEAR_FLAG_DEPTH;
    return D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL;
}


static mcdr::Result<D3D12_CPU_DESCRIPTOR_HANDLE> frameRtvFor(CommandContext* ctx, Dx12Object* tex,
                                                             int mip) {
    if (ctx->frameViewGeneration != gFrameViewGeneration) {
        ctx->rtvCache.clear();
        ctx->dsvCache.clear();
        ctx->frameViewGeneration = gFrameViewGeneration;
    }
    RtvDsvKey key{tex->resource.Get(), static_cast<UINT>(mip)};
    auto it = ctx->rtvCache.find(key);
    if (it != ctx->rtvCache.end()) {
        return it->second;
    }
    if (gNextFrameRtv >= kFrameRtvHeapSize) {
        return mcdr::err("frameRtvFor", "frameRtvFor: frame rtv heap exhausted");
    }
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = gCtx.frameRtvHeap->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(gNextFrameRtv) * gCtx.rtvInc;
    ++gNextFrameRtv;
    D3D12_RENDER_TARGET_VIEW_DESC desc = makeRtvDesc(tex, mip);
    gCtx.device->CreateRenderTargetView(tex->resource.Get(), &desc, cpu);
    ctx->rtvCache.emplace(key, cpu);
    return cpu;
}

mcdr::Result<D3D12_CPU_DESCRIPTOR_HANDLE> acquireTextureRtv(CommandContext* ctx, Dx12Object* tex) {
    if (!ctx || !tex || !tex->resource) {
        return mcdr::err("acquireTextureRtv", "acquireTextureRtv: null ctx/texture/resource");
    }
    return frameRtvFor(ctx, tex, 0);
}

static mcdr::Result<D3D12_CPU_DESCRIPTOR_HANDLE> frameDsvFor(CommandContext* ctx, Dx12Object* tex,
                                                             int mip) {
    if (ctx->frameViewGeneration != gFrameViewGeneration) {
        ctx->rtvCache.clear();
        ctx->dsvCache.clear();
        ctx->frameViewGeneration = gFrameViewGeneration;
    }
    RtvDsvKey key{tex->resource.Get(), static_cast<UINT>(mip)};
    auto it = ctx->dsvCache.find(key);
    if (it != ctx->dsvCache.end()) {
        return it->second;
    }
    if (gNextDsv >= kDsvHeapSize) {
        return mcdr::err("frameDsvFor", "frameDsvFor: dsv heap exhausted");
    }
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = gCtx.dsvHeap->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(gNextDsv) * gCtx.dsvInc;
    ++gNextDsv;
    D3D12_DEPTH_STENCIL_VIEW_DESC desc = makeDsvDesc(tex, mip);
    gCtx.device->CreateDepthStencilView(tex->resource.Get(), &desc, cpu);
    ctx->dsvCache.emplace(key, cpu);
    return cpu;
}

mcdr::Result<void> clearColorTexture(CommandContext* ctx, Dx12Object* tex, float r, float g, float b,
                                     float a) {
    if (!ctx || !ctx->listOpen) {
        return mcdr::err("clearColorTexture", "clearColorTexture: no open command list");
    }
    if (!tex || tex->kind != Dx12Object::Kind::Texture) {
        return mcdr::err("clearColorTexture", "clearColorTexture: invalid texture");
    }
    if (!(tex->usage & 8)) {
        return mcdr::err("clearColorTexture", "clearColorTexture: texture lacks RENDER_ATTACHMENT");
    }
    auto rtvRes = frameRtvFor(ctx, tex, 0);
    if (!rtvRes) return mcdr::err("clearColorTexture", errorMessage(rtvRes.error()));
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = *rtvRes;
    transitionTextureTo(ctx, tex, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const float color[4] = {r, g, b, a};
    ctx->commandList->ClearRenderTargetView(cpu, color, 0, nullptr);
    return {};
}

mcdr::Result<void> clearDepthTexture(CommandContext* ctx, Dx12Object* tex, double depth) {
    if (!ctx || !ctx->listOpen) {
        return mcdr::err("clearDepthTexture", "clearDepthTexture: no open command list");
    }
    if (!tex || tex->kind != Dx12Object::Kind::Texture) {
        return mcdr::err("clearDepthTexture", "clearDepthTexture: invalid texture");
    }
    auto dsvRes = frameDsvFor(ctx, tex, 0);
    if (!dsvRes) return mcdr::err("clearDepthTexture", errorMessage(dsvRes.error()));
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = *dsvRes;
    transitionTextureTo(ctx, tex, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    ctx->commandList->ClearDepthStencilView(cpu, depthClearFlags(tex->dxgiFormat),
                                            static_cast<FLOAT>(depth), 0, 0, nullptr);
    invalidateTerrainOcclusion(ctx, tex->resource.Get());
    return {};
}

mcdr::Result<void> clearStencilTexture(CommandContext* ctx, Dx12Object* tex, int value) {
    if (!ctx || !ctx->listOpen) {
        return mcdr::err("clearStencilTexture", "clearStencilTexture: no open command list");
    }
    if (!tex || tex->kind != Dx12Object::Kind::Texture) {
        return mcdr::err("clearStencilTexture", "clearStencilTexture: invalid texture");
    }
    auto dsvRes = frameDsvFor(ctx, tex, 0);
    if (!dsvRes) return mcdr::err("clearStencilTexture", errorMessage(dsvRes.error()));
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = *dsvRes;
    transitionTextureTo(ctx, tex, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    ctx->commandList->ClearDepthStencilView(cpu, D3D12_CLEAR_FLAG_STENCIL, 1.0f, static_cast<UINT8>(value), 0,
                                            nullptr);
    return {};
}

mcdr::Result<void> clearColorTextureRegion(CommandContext* ctx, Dx12Object* tex, float r, float g, float b,
                                           float a, int x, int y, int w, int h) {
    if (!ctx || !ctx->listOpen) {
        return mcdr::err("clearColorTextureRegion", "clearColorTextureRegion: no open command list");
    }
    if (!tex || tex->kind != Dx12Object::Kind::Texture) {
        return mcdr::err("clearColorTextureRegion", "clearColorTextureRegion: invalid texture");
    }
    if (!(tex->usage & 8)) {
        return mcdr::err("clearColorTextureRegion",
                         "clearColorTextureRegion: texture lacks RENDER_ATTACHMENT");
    }
    if (w <= 0 || h <= 0) return {};
    auto rtvRes = frameRtvFor(ctx, tex, 0);
    if (!rtvRes) return mcdr::err("clearColorTextureRegion", errorMessage(rtvRes.error()));
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = *rtvRes;
    transitionTextureTo(ctx, tex, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const float color[4] = {r, g, b, a};
    D3D12_RECT rc{x, y, x + w, y + h};
    ctx->commandList->ClearRenderTargetView(cpu, color, 1, &rc);
    return {};
}

mcdr::Result<void> clearDepthTextureRegion(CommandContext* ctx, Dx12Object* tex, double depth, int x, int y,
                                           int w, int h) {
    if (!ctx || !ctx->listOpen) {
        return mcdr::err("clearDepthTextureRegion", "clearDepthTextureRegion: no open command list");
    }
    if (!tex || tex->kind != Dx12Object::Kind::Texture) {
        return mcdr::err("clearDepthTextureRegion", "clearDepthTextureRegion: invalid texture");
    }
    if (w <= 0 || h <= 0) return {};
    auto dsvRes = frameDsvFor(ctx, tex, 0);
    if (!dsvRes) return mcdr::err("clearDepthTextureRegion", errorMessage(dsvRes.error()));
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = *dsvRes;
    transitionTextureTo(ctx, tex, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    D3D12_RECT rc{x, y, x + w, y + h};
    ctx->commandList->ClearDepthStencilView(cpu, depthClearFlags(tex->dxgiFormat),
                                            static_cast<FLOAT>(depth), 0, 1, &rc);
    invalidateTerrainOcclusion(ctx, tex->resource.Get());
    return {};
}

mcdr::Result<void> copyBufferToTexture(CommandContext* ctx, Dx12Object* srcBuf, long long srcOffset,
                                       int srcWidth, int srcHeight, Dx12Object* dstTex, int mip, int layer,
                                       int dstX, int dstY, int w, int h) {
    if (!ctx || !ctx->listOpen) {
        return mcdr::err("copyBufferToTexture", "copyBufferToTexture: no open command list");
    }
    if (!srcBuf || srcBuf->kind != Dx12Object::Kind::Buffer || !dstTex
        || dstTex->kind != Dx12Object::Kind::Texture) {
        return mcdr::err("copyBufferToTexture", "copyBufferToTexture: invalid handle");
    }
    if (w <= 0 || h <= 0 || srcWidth <= 0 || srcHeight <= 0 || srcOffset < 0) {
        return mcdr::err("copyBufferToTexture", "copyBufferToTexture: non-positive size");
    }
    const auto textureDesc = dstTex->resource->GetDesc();
    D3D12_FEATURE_DATA_FORMAT_INFO formatInfo{textureDesc.Format};
    if (FAILED(gCtx.device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &formatInfo, sizeof(formatInfo)))
        || formatInfo.PlaneCount != 1 || textureDesc.SampleDesc.Count != 1) {
        return mcdr::err("copyBufferToTexture",
                         "buffer upload requires a single-plane, single-sample texture");
    }
    if (mip < 0 || mip >= textureDesc.MipLevels || layer < 0 ||
        layer >= textureDesc.DepthOrArraySize) {
        return mcdr::err("copyBufferToTexture", "copyBufferToTexture: subresource is out of range");
    }
    if (dstX < 0 || dstY < 0) {
        return mcdr::err("copyBufferToTexture", "copyBufferToTexture: negative destination offset");
    }
    const UINT mipWidth = static_cast<UINT>(std::max<UINT64>(1, textureDesc.Width >> mip));
    const UINT mipHeight = std::max<UINT>(1, textureDesc.Height >> mip);
    if (static_cast<UINT64>(dstX) + static_cast<UINT64>(w) > mipWidth
        || static_cast<UINT64>(dstY) + static_cast<UINT64>(h) > mipHeight) {
        return mcdr::err("copyBufferToTexture", "copyBufferToTexture: destination region is out of range");
    }
    const UINT blockWidth = blockWidthFor(dstTex->dxgiFormat);
    if (blockWidth > 1 && ((dstX % static_cast<int>(blockWidth)) != 0 || (dstY % static_cast<int>(blockWidth))
                           != 0
                           || (w % static_cast<int>(blockWidth)) != 0 && dstX + w != static_cast<int>(
                               mipWidth)
                           || (h % static_cast<int>(blockWidth)) != 0 && dstY + h != static_cast<int>(
                               mipHeight))) {
        return mcdr::err("copyBufferToTexture",
                         "copyBufferToTexture: compressed region is not block aligned");
    }
    const UINT64 rowBytes64 = compactRowBytesFor(dstTex->dxgiFormat, static_cast<UINT>(w));
    const UINT64 srcRowBytes64 = compactRowBytesFor(dstTex->dxgiFormat, static_cast<UINT>(srcWidth));
    const UINT rows = compactRowsFor(dstTex->dxgiFormat, static_cast<UINT>(h));
    if (rowBytes64 > UINT_MAX || srcRowBytes64 > UINT_MAX || w > srcWidth || h > srcHeight
        || static_cast<UINT64>(srcOffset) > static_cast<UINT64>(srcBuf->size)) {
        return mcdr::err("copyBufferToTexture", "source buffer does not contain the requested footprint");
    }
    const UINT64 sourceRemaining = static_cast<UINT64>(srcBuf->size) - static_cast<UINT64>(srcOffset);
    if (rowBytes64 > sourceRemaining
        || (rows > 1 && srcRowBytes64 > (sourceRemaining - rowBytes64) / (rows - 1))) {
        return mcdr::err("copyBufferToTexture", "source buffer does not contain the requested footprint");
    }
    if (isDepthStencilFormat(dstTex->dxgiFormat)
        && (dstX != 0 || dstY != 0 || w != static_cast<int>(mipWidth) || h != static_cast<int>(mipHeight))) {
        return mcdr::err("copyBufferToTexture", "depth/stencil uploads require a complete subresource");
    }

    constexpr UINT kPitchAlign = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
    const UINT rowBytes = static_cast<UINT>(rowBytes64);
    const UINT srcRowBytes = static_cast<UINT>(srcRowBytes64);
    const bool aligned = srcRowBytes % kPitchAlign == 0
        && srcOffset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT == 0;

    UINT subresource = static_cast<UINT>(mip + layer * dstTex->resource->GetDesc().MipLevels);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT copyFootprint{};
    UINT footprintRows = 0;
    UINT64 footprintRowBytes = 0;
    UINT64 footprintBytes = 0;
    gCtx.device->GetCopyableFootprints(&textureDesc, subresource, 1, 0, &copyFootprint,
                                       &footprintRows, &footprintRowBytes, &footprintBytes);
    if (footprintBytes == UINT64_MAX || footprintRows == 0 || footprintRowBytes == 0
        || (w == static_cast<int>(mipWidth) && footprintRowBytes != rowBytes64)) {
        return mcdr::err("copyBufferToTexture", "texture footprint does not match the compact buffer layout");
    }
    transitionBufferTo(ctx, srcBuf, D3D12_RESOURCE_STATE_COPY_SOURCE);
    transitionTextureTo(ctx, dstTex, D3D12_RESOURCE_STATE_COPY_DEST);
    if (dstTex->usage & 16) {
        DBG_LOG_DEBUG("copyBufferToTexture: CUBE dst=%p mip=%d layer=%d subres=%u srcOff=%lld srcW=%d "
                      "srcH=%d w=%d h=%d rowBytes=%u aligned=%d",
                      (void*)dstTex, mip, layer, subresource, (long long)srcOffset, srcWidth, srcHeight, w, h,
                      srcRowBytes, (int)aligned);
    }
    if (aligned) {
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = srcBuf->resource.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint.Offset = static_cast<UINT64>(srcOffset);
        src.PlacedFootprint.Footprint.Format = copyFootprint.Footprint.Format;
        src.PlacedFootprint.Footprint.Width = static_cast<UINT>(w);
        src.PlacedFootprint.Footprint.Height = static_cast<UINT>(h);
        src.PlacedFootprint.Footprint.Depth = 1;
        src.PlacedFootprint.Footprint.RowPitch = srcRowBytes;
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = dstTex->resource.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = subresource;
        ctx->commandList->CopyTextureRegion(&dst, static_cast<UINT>(dstX), static_cast<UINT>(dstY), 0, &src,
                                            nullptr);
    } else {
        const UINT pitch = alignedPitch(rowBytes);
        const UINT64 scratchSize = static_cast<UINT64>(pitch) * rows;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = scratchSize;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> scratch;
        if (FAILED(
            d3d12_mc::frame_calls::createCommittedResource(gCtx.device, &heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                IID_PPV_ARGS(&scratch)))) {
            ctx->recordingFailed.store(true, std::memory_order_release);
            return mcdr::err("copyBufferToTexture", "aligned upload footprint allocation failed");
        }
        ctx->recordingLeases[ctx->currentListSlot].push_back(
            std::make_shared<ComPtr<ID3D12Resource>>(scratch));
        for (UINT row = 0; row < rows; ++row) {
            ctx->commandList->CopyBufferRegion(scratch.Get(), static_cast<UINT64>(row) * pitch,
                                               srcBuf->resource.Get(),
                                               static_cast<UINT64>(srcOffset) + static_cast<UINT64>(row) *
                                               srcRowBytes,
                                               rowBytes);
        }
        D3D12_RESOURCE_BARRIER scratchBarrier{};
        scratchBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        scratchBarrier.Transition.pResource = scratch.Get();
        scratchBarrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        scratchBarrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        scratchBarrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        frame_calls::resourceBarrier(ctx->commandList, 1, &scratchBarrier);
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = scratch.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint.Offset = 0;
        src.PlacedFootprint.Footprint.Format = copyFootprint.Footprint.Format;
        src.PlacedFootprint.Footprint.Width = static_cast<UINT>(w);
        src.PlacedFootprint.Footprint.Height = static_cast<UINT>(h);
        src.PlacedFootprint.Footprint.Depth = 1;
        src.PlacedFootprint.Footprint.RowPitch = pitch;
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = dstTex->resource.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = subresource;
        ctx->commandList->CopyTextureRegion(&dst, static_cast<UINT>(dstX), static_cast<UINT>(dstY), 0, &src,
                                            nullptr);
    }
    transitionTextureTo(ctx, dstTex, D3D12_RESOURCE_STATE_COMMON);
    return {};
}

mcdr::Result<void> copyTextureToBuffer(CommandContext* ctx, Dx12Object* srcTex, int mip, int layer,
                                       int srcX, int srcY, int w, int h, Dx12Object* dstBuf,
                                       long long dstOffset) {
    if (!ctx || !ctx->listOpen) {
        return mcdr::err("copyTextureToBuffer", "copyTextureToBuffer: no open command list");
    }
    if (!srcTex || srcTex->kind != Dx12Object::Kind::Texture || !dstBuf
        || dstBuf->kind != Dx12Object::Kind::Buffer) {
        return mcdr::err("copyTextureToBuffer", "copyTextureToBuffer: invalid handle");
    }
    if (w <= 0 || h <= 0 || dstOffset < 0) {
        return mcdr::err("copyTextureToBuffer", "copyTextureToBuffer: non-positive size");
    }
    const auto textureDesc = srcTex->resource->GetDesc();
    D3D12_FEATURE_DATA_FORMAT_INFO formatInfo{textureDesc.Format};
    if (FAILED(gCtx.device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &formatInfo, sizeof(formatInfo)))
        || formatInfo.PlaneCount != 1 || textureDesc.SampleDesc.Count != 1) {
        return mcdr::err("copyTextureToBuffer",
                         "buffer readback requires a single-plane, single-sample texture");
    }
    if (mip < 0 || mip >= textureDesc.MipLevels || layer < 0 ||
        layer >= textureDesc.DepthOrArraySize) {
        return mcdr::err("copyTextureToBuffer", "copyTextureToBuffer: subresource is out of range");
    }
    const UINT mipWidth = static_cast<UINT>(std::max<UINT64>(1, textureDesc.Width >> mip));
    const UINT mipHeight = std::max<UINT>(1, textureDesc.Height >> mip);
    if (srcX < 0 || srcY < 0 || static_cast<UINT64>(srcX) + static_cast<UINT64>(w) > mipWidth
        || static_cast<UINT64>(srcY) + static_cast<UINT64>(h) > mipHeight) {
        return mcdr::err("copyTextureToBuffer", "copyTextureToBuffer: source region is out of range");
    }
    const UINT blockWidth = blockWidthFor(srcTex->dxgiFormat);
    if (blockWidth > 1 && ((srcX % static_cast<int>(blockWidth)) != 0 || (srcY % static_cast<int>(blockWidth))
                           != 0
                           || (w % static_cast<int>(blockWidth)) != 0 && srcX + w != static_cast<int>(
                               mipWidth)
                           || (h % static_cast<int>(blockWidth)) != 0 && srcY + h != static_cast<int>(
                               mipHeight))) {
        return mcdr::err("copyTextureToBuffer",
                         "copyTextureToBuffer: compressed region is not block aligned");
    }
    const UINT64 rowBytes64 = compactRowBytesFor(srcTex->dxgiFormat, static_cast<UINT>(w));
    const UINT rows = compactRowsFor(srcTex->dxgiFormat, static_cast<UINT>(h));
    if (rowBytes64 > UINT_MAX) {
        return mcdr::err("copyTextureToBuffer", "copyTextureToBuffer: row footprint is too large");
    }
    const UINT rowBytes = static_cast<UINT>(rowBytes64);
    if (isDepthStencilFormat(srcTex->dxgiFormat)
        && (srcX != 0 || srcY != 0 || w != static_cast<int>(mipWidth) || h != static_cast<int>(mipHeight))) {
        return mcdr::err("copyTextureToBuffer", "depth/stencil readback requires a complete subresource");
    }

    transitionTextureTo(ctx, srcTex, D3D12_RESOURCE_STATE_COPY_SOURCE);
    transitionBufferTo(ctx, dstBuf, D3D12_RESOURCE_STATE_COPY_DEST);

    UINT subresource = static_cast<UINT>(mip + layer * srcTex->resource->GetDesc().MipLevels);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT copyFootprint{};
    UINT footprintRows = 0;
    UINT64 footprintRowBytes = 0;
    UINT64 footprintBytes = 0;
    gCtx.device->GetCopyableFootprints(&textureDesc, subresource, 1, 0, &copyFootprint,
                                       &footprintRows, &footprintRowBytes, &footprintBytes);
    if (footprintBytes == UINT64_MAX || footprintRows == 0 || footprintRowBytes == 0
        || (w == static_cast<int>(mipWidth) && footprintRowBytes != rowBytes64)) {
        return mcdr::err("copyTextureToBuffer", "texture footprint does not match the compact buffer layout");
    }
    bool aligned = (rowBytes % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT) == 0 && (dstOffset % 512) == 0;
    if (static_cast<UINT64>(dstOffset) > static_cast<UINT64>(dstBuf->size)
        || static_cast<UINT64>(rowBytes) * rows > static_cast<UINT64>(dstBuf->size) - static_cast<UINT64>(
            dstOffset)) {
        return mcdr::err("copyTextureToBuffer", "copyTextureToBuffer: destination buffer too small");
    }

    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = srcTex->resource.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = subresource;
    if (aligned) {
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = dstBuf->resource.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Offset = static_cast<UINT64>(dstOffset);
        dst.PlacedFootprint.Footprint.Format = copyFootprint.Footprint.Format;
        dst.PlacedFootprint.Footprint.Width = static_cast<UINT>(w);
        dst.PlacedFootprint.Footprint.Height = static_cast<UINT>(h);
        dst.PlacedFootprint.Footprint.Depth = 1;
        dst.PlacedFootprint.Footprint.RowPitch =
            (w == static_cast<int>(mipWidth)) ? copyFootprint.Footprint.RowPitch : alignedPitch(rowBytes);
        D3D12_BOX srcBox{static_cast<UINT>(srcX), static_cast<UINT>(srcY), 0,
                         static_cast<UINT>(srcX + w), static_cast<UINT>(srcY + h), 1};
        ctx->commandList->CopyTextureRegion(&dst, 0, 0, 0, &src,
                                            isDepthStencilFormat(srcTex->dxgiFormat) ? nullptr : &srcBox);
    } else {
        const UINT pitch = alignedPitch(rowBytes);
        const UINT64 scratchSize = static_cast<UINT64>(pitch) * rows;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = scratchSize;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> scratch;
        if (FAILED(
            d3d12_mc::frame_calls::createCommittedResource(gCtx.device, &heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                IID_PPV_ARGS(&scratch)))) {
            return mcdr::err("copyTextureToBuffer", "aligned readback footprint allocation failed");
        }
        ctx->recordingLeases[ctx->currentListSlot].push_back(
            std::make_shared<ComPtr<ID3D12Resource>>(scratch));
        D3D12_TEXTURE_COPY_LOCATION scratchLocation{};
        scratchLocation.pResource = scratch.Get();
        scratchLocation.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        scratchLocation.PlacedFootprint.Offset = 0;
        scratchLocation.PlacedFootprint.Footprint.Format = copyFootprint.Footprint.Format;
        scratchLocation.PlacedFootprint.Footprint.Width = static_cast<UINT>(w);
        scratchLocation.PlacedFootprint.Footprint.Height = static_cast<UINT>(h);
        scratchLocation.PlacedFootprint.Footprint.Depth = 1;
        scratchLocation.PlacedFootprint.Footprint.RowPitch = pitch;
        D3D12_BOX srcBox{static_cast<UINT>(srcX), static_cast<UINT>(srcY), 0,
                         static_cast<UINT>(srcX + w), static_cast<UINT>(srcY + h), 1};
        ctx->commandList->CopyTextureRegion(&scratchLocation, 0, 0, 0, &src,
                                            isDepthStencilFormat(srcTex->dxgiFormat) ? nullptr : &srcBox);
        D3D12_RESOURCE_BARRIER scratchBarrier{};
        scratchBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        scratchBarrier.Transition.pResource = scratch.Get();
        scratchBarrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        scratchBarrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        scratchBarrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        frame_calls::resourceBarrier(ctx->commandList, 1, &scratchBarrier);
        for (UINT row = 0; row < rows; ++row) {
            ctx->commandList->CopyBufferRegion(dstBuf->resource.Get(),
                                               static_cast<UINT64>(dstOffset) + static_cast<UINT64>(row) *
                                               rowBytes,
                                               scratch.Get(), static_cast<UINT64>(row) * pitch, rowBytes);
        }
    }
    transitionTextureTo(ctx, srcTex, D3D12_RESOURCE_STATE_COMMON);
    return {};
}

mcdr::Result<void> copyTextureToTexture(CommandContext* ctx, Dx12Object* srcTex, Dx12Object* dstTex, int mip,
                                        int layer, int srcX, int srcY, int dstX, int dstY, int w, int h) {
    if (!ctx || !ctx->listOpen) {
        return mcdr::err("copyTextureToTexture", "copyTextureToTexture: no open command list");
    }
    if (!srcTex || srcTex->kind != Dx12Object::Kind::Texture || !dstTex
        || dstTex->kind != Dx12Object::Kind::Texture) {
        return mcdr::err("copyTextureToTexture", "copyTextureToTexture: invalid handle");
    }
    if (w <= 0 || h <= 0) {
        return mcdr::err("copyTextureToTexture", "copyTextureToTexture: non-positive size");
    }
    if (srcTex->dxgiFormat != dstTex->dxgiFormat) {
        return mcdr::err("copyTextureToTexture", "copyTextureToTexture: format mismatch");
    }
    const auto sourceDesc = srcTex->resource->GetDesc();
    const auto destinationDesc = dstTex->resource->GetDesc();
    D3D12_FEATURE_DATA_FORMAT_INFO sourceFormatInfo{sourceDesc.Format};
    if (FAILED(
        gCtx.device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &sourceFormatInfo, sizeof(sourceFormatInfo
        ))) ||
        sourceFormatInfo.PlaneCount == 0) {
        return mcdr::err("copyTextureToTexture", "cannot determine texture plane count");
    }
    if (mip < 0 || mip >= sourceDesc.MipLevels || mip >= destinationDesc.MipLevels || layer < 0
        || layer >= sourceDesc.DepthOrArraySize || layer >= destinationDesc.DepthOrArraySize) {
        return mcdr::err("copyTextureToTexture", "copyTextureToTexture: subresource is out of range");
    }
    const UINT sourceWidth = static_cast<UINT>(std::max<UINT64>(1, sourceDesc.Width >> mip));
    const UINT sourceHeight = std::max<UINT>(1, sourceDesc.Height >> mip);
    const UINT destinationWidth = static_cast<UINT>(std::max<UINT64>(1, destinationDesc.Width >> mip));
    const UINT destinationHeight = std::max<UINT>(1, destinationDesc.Height >> mip);
    if (srcX < 0 || srcY < 0 || dstX < 0 || dstY < 0
        || static_cast<UINT64>(srcX) + static_cast<UINT64>(w) > sourceWidth
        || static_cast<UINT64>(srcY) + static_cast<UINT64>(h) > sourceHeight
        || static_cast<UINT64>(dstX) + static_cast<UINT64>(w) > destinationWidth
        || static_cast<UINT64>(dstY) + static_cast<UINT64>(h) > destinationHeight) {
        return mcdr::err("copyTextureToTexture", "copyTextureToTexture: copy region is out of range");
    }
    const UINT blockWidth = blockWidthFor(srcTex->dxgiFormat);
    if (blockWidth > 1 && ((srcX % static_cast<int>(blockWidth)) != 0 || (srcY % static_cast<int>(blockWidth))
                           != 0
                           || (dstX % static_cast<int>(blockWidth)) != 0 || (
                               dstY % static_cast<int>(blockWidth)) != 0
                           || (w % static_cast<int>(blockWidth)) != 0
                           && (srcX + w != static_cast<int>(sourceWidth) || dstX + w != static_cast<int>(
                                   destinationWidth))
                           || (h % static_cast<int>(blockWidth)) != 0
                           && (srcY + h != static_cast<int>(sourceHeight) || dstY + h != static_cast<int>(
                                   destinationHeight)))) {
        return mcdr::err("copyTextureToTexture",
                         "copyTextureToTexture: compressed region is not block aligned");
    }
    const bool wholeSubresource =
        ((sourceDesc.Flags | destinationDesc.Flags) & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 ||
        isDepthStencilFormat(srcTex->dxgiFormat) ||
        sourceDesc.SampleDesc.Count > 1 || destinationDesc.SampleDesc.Count > 1;
    if (wholeSubresource &&
        (mip < 0 || mip >= sourceDesc.MipLevels || mip >= destinationDesc.MipLevels ||
         srcX != 0 || srcY != 0 || dstX != 0 || dstY != 0 ||
         static_cast<UINT64>(w) != sourceWidth ||
         static_cast<UINT>(h) != sourceHeight ||
         sourceDesc.Width != destinationDesc.Width || sourceDesc.Height != destinationDesc.Height ||
         sourceDesc.SampleDesc.Count != destinationDesc.SampleDesc.Count)) {
        return mcdr::err("copyTextureToTexture", "depth/MSAA copy requires a complete matching subresource");
    }
    UINT srcSub = static_cast<UINT>(mip + layer * srcTex->resource->GetDesc().MipLevels);
    UINT dstSub = static_cast<UINT>(mip + layer * dstTex->resource->GetDesc().MipLevels);
    transitionTextureTo(ctx, srcTex, D3D12_RESOURCE_STATE_COPY_SOURCE);
    transitionTextureTo(ctx, dstTex, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = srcTex->resource.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = srcSub;
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = dstTex->resource.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.SubresourceIndex = dstSub;
    D3D12_BOX srcBox{static_cast<UINT>(srcX), static_cast<UINT>(srcY), 0,
                     static_cast<UINT>(srcX + w), static_cast<UINT>(srcY + h), 1};
    for (UINT plane = 0; plane < sourceFormatInfo.PlaneCount; ++plane) {
        src.SubresourceIndex = srcSub + plane * sourceDesc.MipLevels * sourceDesc.DepthOrArraySize;
        dst.SubresourceIndex = dstSub + plane * destinationDesc.MipLevels * destinationDesc.DepthOrArraySize;
        ctx->commandList->CopyTextureRegion(&dst, static_cast<UINT>(dstX), static_cast<UINT>(dstY), 0, &src,
                                            wholeSubresource ? nullptr : &srcBox);
    }
    transitionTextureTo(ctx, srcTex, D3D12_RESOURCE_STATE_COMMON);
    transitionTextureTo(ctx, dstTex, D3D12_RESOURCE_STATE_COMMON);
    return {};
}

mcdr::Result<void> setRasterMotionTarget(void* rawContext, void* rawWorldColor, void* rawWorldDepth,
                                         void* rawMotion) {
    auto* context = static_cast<CommandContext*>(rawContext);
    if (!context) return mcdr::err("setRasterMotionTarget", "null command context");
    if (!rawWorldColor && !rawWorldDepth && !rawMotion) {
        if (context->activeMotionTarget) {
            if (!context->listOpen || !context->commandList) {
                return mcdr::err("setRasterMotionTarget",
                                 "active motion attachment has no recording context");
            }
            auto targets = context->activePassRtvs;
            if (context->additionalColorTarget) targets.push_back(context->additionalColorRtv);
            context->commandList->OMSetRenderTargets(static_cast<UINT>(targets.size()),
                                                     targets.empty() ? nullptr : targets.data(), FALSE,
                                                     context->activeDepthTarget
                                                         ? &context->activePassDsv
                                                         : nullptr);
            if (const auto result = transitionAttachmentRanges(context, context->activeMotionTarget, true); !
                result) return result;
            context->activeMotionTarget = nullptr;
            context->activeMotionRtv = {};
            context->rasterMotionSelected = false;
            context->activePassBoundColorCount = static_cast<UINT>(targets.size());
            context->cachedPso = nullptr;
            context->currentPipeline = nullptr;
            invalidateGraphicsInputBindings(context, false);
        }
        context->rasterMotionWorldColor = nullptr;
        context->rasterMotionWorldDepth = nullptr;
        context->rasterMotionTarget = nullptr;
        context->rasterMotionLeases.clear();
        return {};
    }
    if (!context->listOpen || !context->commandList || context->submissionFailed || context->inRenderPass ||
        !rawWorldColor || !rawWorldDepth || !rawMotion) {
        return mcdr::err("setRasterMotionTarget",
                         "registration requires a complete target and idle recording pass");
    }
    auto* worldColor = static_cast<Dx12Object*>(rawWorldColor);
    auto* worldDepth = static_cast<Dx12Object*>(rawWorldDepth);
    auto* motion = static_cast<Dx12Object*>(rawMotion);
    auto valid = [](Dx12Object* texture) {
        if (texture->kind != Dx12Object::Kind::Texture || !texture->resource || !(texture->usage & 8)) return
            false;
        const auto description = texture->resource->GetDesc();
        return description.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && description.Width > 0 &&
               description.Height > 0 && description.MipLevels == 1 && description.DepthOrArraySize == 1 &&
               description.SampleDesc.Count == 1;
    };
    if (!valid(worldColor) || !valid(worldDepth) || !valid(motion) ||
        worldDepth->dxgiFormat != DXGI_FORMAT_D32_FLOAT || isDepthStencilFormat(worldColor->dxgiFormat) ||
        motion->dxgiFormat != DXGI_FORMAT_R32G32B32A32_FLOAT ||
        worldColor->resource.Get() == worldDepth->resource.Get() ||
        worldColor->resource.Get() == motion->resource.Get() ||
        worldDepth->resource.Get() == motion->resource.Get()) {
        return mcdr::err("setRasterMotionTarget", "invalid texture format, usage, shape or alias");
    }
    const auto colorDescription = worldColor->resource->GetDesc();
    const auto depthDescription = worldDepth->resource->GetDesc();
    const auto motionDescription = motion->resource->GetDesc();
    if (colorDescription.Width != depthDescription.Width || colorDescription.Height != depthDescription.Height
        ||
        colorDescription.Width != motionDescription.Width || colorDescription.Height != motionDescription.
        Height ||
        !(colorDescription.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) ||
        !(depthDescription.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ||
        !(motionDescription.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) {
        return mcdr::err("setRasterMotionTarget",
                         "motion and world attachments have incompatible dimensions or flags");
    }
    std::vector<std::shared_ptr<void>> leases;
    leases.push_back(retainObjectLease(worldColor));
    leases.push_back(retainObjectLease(worldDepth));
    leases.push_back(retainObjectLease(motion));
    context->rasterMotionLeases = std::move(leases);
    context->rasterMotionWorldColor = worldColor;
    context->rasterMotionWorldDepth = worldDepth;
    context->rasterMotionTarget = motion;
    return {};
}

mcdr::Result<void> setAdditionalColorTarget(void* rawContext, void* rawTarget) {
    auto* context = static_cast<CommandContext*>(rawContext);
    auto* target = static_cast<Dx12Object*>(rawTarget);
    if (!context || !context->listOpen || !context->inRenderPass)
        return mcdr::err("setAdditionalColorTarget", "an open render pass is required");
    if (context->additionalColorTarget == target) return {};
    invalidateGraphicsBindingReadCache(context);
    auto targets = context->activePassRtvs;
    D3D12_CPU_DESCRIPTOR_HANDLE additional{};
    if (target) {
        if (targets.empty() || targets.size() + 1u + (context->rasterMotionSelected ? 1u : 0u) >
            D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT ||
            target->kind != Dx12Object::Kind::Texture || !(target->usage & 8))
            return mcdr::err("setAdditionalColorTarget", "additional color attachment is incompatible");
        const auto source = context->activeColorTargets.front()->resource->GetDesc();
        const auto destination = target->resource->GetDesc();
        if (source.Width != destination.Width || source.Height != destination.Height ||
            source.SampleDesc.Count != destination.SampleDesc.Count ||
            destination.DepthOrArraySize != 1 ||
            (context->activeMotionTarget && target->resource.Get() == context->activeMotionTarget->resource.
             Get()) ||
            (context->activeDepthTarget && target->resource.Get() == context->activeDepthTarget->resource.
             Get()) ||
            std::any_of(context->activeColorTargets.begin(), context->activeColorTargets.end(),
                        [&](const auto* color) { return color->resource.Get() == target->resource.Get(); }))
            return mcdr::err("setAdditionalColorTarget", "additional color extent or alias is invalid");
        auto rtv = frameRtvFor(context, target, 0);
        if (!rtv) return std::unexpected<mcdr::Error>(std::move(rtv.error()));
        additional = *rtv;
        if (const auto result = addAttachmentRanges(context, target, 0, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                    false); !result)
            return result;
        if (const auto result = transitionAttachmentRanges(context, target, false); !result) return result;
        retainObjectForRecording(context, target);
        targets.push_back(additional);
    }
    if (context->rasterMotionSelected) targets.push_back(context->activeMotionRtv);
    context->additionalColorTarget = target;
    context->additionalColorRtv = additional;
    context->commandList->OMSetRenderTargets(static_cast<UINT>(targets.size()), targets.data(), FALSE,
                                             context->activeDepthTarget ? &context->activePassDsv : nullptr);
    context->activePassBoundColorCount = static_cast<UINT>(targets.size());
    return {};
}

mcdr::Result<void> beginRenderPass(CommandContext* ctx, Dx12Object* const* colorViews, int colorCount,
                                   const int* colorMips, const int* colorClearFlags,
                                   const float* clearColors, Dx12Object* depthView, int depthMip,
                                   int depthClearFlag, double depthClearValue, int x, int y, int w, int h) {
    if (!ctx || !ctx->listOpen) {
        return mcdr::err("beginRenderPass", "beginRenderPass: no open command list");
    }
    if (ctx->inRenderPass) {
        return mcdr::err("beginRenderPass", "beginRenderPass: render pass already open");
    }
    if (colorCount < 0 || colorCount > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT ||
        (colorCount > 0 && !colorViews)) {
        return mcdr::err("beginRenderPass", "beginRenderPass: negative color count");
    }

    ctx->activeColorTargets.clear();
    ctx->activeColorTargetsTouched.clear();
    ctx->activeDepthTarget = nullptr;
    ctx->activeAttachmentRanges.clear();
    ctx->attachmentExit = AttachmentExit::Common;
    invalidateGraphicsBindingReadCache(ctx);
    ctx->activePassRtvs.clear();
    ctx->additionalColorTarget = nullptr;
    ctx->additionalColorRtv = {};
    ctx->activePassDsv = {};
    ctx->activeMotionRtv = {};
    ctx->activeMotionTarget = nullptr;
    ctx->rasterMotionSelected = false;

    auto& rtvs = ctx->activePassRtvs;
    rtvs.reserve(static_cast<size_t>(colorCount));
    for (int i = 0; i < colorCount; ++i) {
        Dx12Object* tex = colorViews[i];
        if (!tex) continue;
        if (tex->kind != Dx12Object::Kind::Texture || !(tex->usage & 8)) {
            return mcdr::err("beginRenderPass",
                             "beginRenderPass: invalid color attachment (needs RENDER_ATTACHMENT)");
        }
        int mip = colorMips ? colorMips[i] : 0;
        auto rtvRes = frameRtvFor(ctx, tex, mip);
        if (!rtvRes) return std::unexpected<mcdr::Error>(std::move(rtvRes.error()));
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = *rtvRes;
        rtvs.push_back(cpu);
        ctx->activeColorTargets.push_back(tex);
        DBG_LOG_DEBUG("beginRenderPass color[%d] tex=%p rtv=%p mip=%d dims=%ux%u fmt=%d", i, (void*)tex,
                      (void*)cpu.ptr, mip, (UINT)tex->resource->GetDesc().Width,
                      (UINT)tex->resource->GetDesc().Height, (int)tex->dxgiFormat);
        if (const auto result = addAttachmentRanges(ctx, tex, mip, D3D12_RESOURCE_STATE_RENDER_TARGET, false);
            !result) return result;
        retainObjectForRecording(ctx, tex);
    }

    ctx->activeColorTargetsTouched.assign(ctx->activeColorTargets.size(), false);

    D3D12_CPU_DESCRIPTOR_HANDLE dsv{};
    bool hasDsv = false;
    if (depthView) {
        if (depthView->kind != Dx12Object::Kind::Texture) {
            return mcdr::err("beginRenderPass", "beginRenderPass: invalid depth attachment");
        }
        auto dsvRes = frameDsvFor(ctx, depthView, depthMip);
        if (!dsvRes) return std::unexpected<mcdr::Error>(std::move(dsvRes.error()));
        dsv = *dsvRes;
        hasDsv = true;
        ctx->activeDepthTarget = depthView;
        if (const auto result = addAttachmentRanges(ctx, depthView, depthMip,
                                                    D3D12_RESOURCE_STATE_DEPTH_WRITE,
                                                    true); !result) return result;
        retainObjectForRecording(ctx, depthView);
    }

    if (colorCount == 1 && rtvs.size() == 1 && colorViews[0] == ctx->rasterMotionWorldColor &&
        depthView == ctx->rasterMotionWorldDepth && ctx->rasterMotionTarget &&
        (!colorMips || colorMips[0] == 0) && depthMip == 0) {
        auto motionRtv = frameRtvFor(ctx, ctx->rasterMotionTarget, 0);
        if (!motionRtv) return std::unexpected<mcdr::Error>(std::move(motionRtv.error()));
        ctx->activeMotionRtv = *motionRtv;
        ctx->activeMotionTarget = ctx->rasterMotionTarget;
        if (const auto result = addAttachmentRanges(ctx, ctx->activeMotionTarget, 0,
                                                    D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                    false); !result) return result;
        retainObjectForRecording(ctx, ctx->rasterMotionWorldColor);
        retainObjectForRecording(ctx, ctx->rasterMotionWorldDepth);
        retainObjectForRecording(ctx, ctx->activeMotionTarget);
    }
    if (const auto result = transitionAttachmentRanges(ctx, nullptr, false); !result) return result;
    if (colorClearFlags && clearColors) {
        size_t rtv = 0;
        for (int i = 0; i < colorCount; ++i) {
            if (!colorViews[i]) continue;
            if (colorClearFlags[i])
                ctx->commandList->ClearRenderTargetView(rtvs[rtv], clearColors + i * 4, 0, nullptr);
            ++rtv;
        }
    }
    if (depthView && depthClearFlag) {
        ctx->commandList->ClearDepthStencilView(dsv, depthClearFlags(depthView->dxgiFormat),
                                                static_cast<FLOAT>(depthClearValue), 0, 0, nullptr);
        invalidateTerrainOcclusion(ctx, depthView->resource.Get());
    }
    ctx->activePassDsv = dsv;
    ctx->activePassBoundColorCount = static_cast<UINT>(rtvs.size());
    ctx->commandList->OMSetRenderTargets(static_cast<UINT>(rtvs.size()), rtvs.empty() ? nullptr : rtvs.data(),
                                         false, hasDsv ? &dsv : nullptr);
    D3D12_VIEWPORT vp{static_cast<FLOAT>(x),
                      static_cast<FLOAT>(y),
                      static_cast<FLOAT>(w),
                      static_cast<FLOAT>(h),
                      0.0f,
                      1.0f};
    ctx->commandList->RSSetViewports(1, &vp);
    D3D12_RECT scissor{x, y, x + w, y + h};
    ctx->commandList->RSSetScissorRects(1, &scissor);
    ctx->graphicsDrawState.viewport = vp;
    ctx->graphicsDrawState.scissor = scissor;
    ctx->graphicsDrawState.viewportValid = true;
    ctx->graphicsDrawState.scissorValid = true;
    ctx->inRenderPass = 1;
    frame_calls::record(FrameCall::RenderPasses);
    DBG_LOG_DEBUG("beginRenderPass: ctx=%p colorCount=%d area=%d,%d %dx%d depth=%s", (void*)ctx, colorCount,
                  x, y, w, h, depthView ? "yes" : "no");
    for (int i = 0; i < colorCount; ++i) {
        if (colorViews[i]) {
#ifdef DX12_DEBUG_VERBOSE
            auto* tex = colorViews[i];
            auto desc = tex->resource->GetDesc();
            const float* cc = clearColors ? (clearColors + i * 4) : nullptr;
            DBG_LOG_DEBUG("beginRenderPass color[%d] tex=%p dims=%ux%u fmt=%d clear=(%.3f,%.3f,%.3f,%.3f)", i,
                          (void*)tex, (UINT)desc.Width, (UINT)desc.Height, (int)tex->dxgiFormat,
                          cc ? (double)cc[0] : 0.0, cc ? (double)cc[1] : 0.0, cc ? (double)cc[2] : 0.0,
                          cc ? (double)cc[3] : 0.0);
#endif
        }
    }
    return {};
}

mcdr::Result<void> endRenderPass(CommandContext* ctx) {
    if (!ctx) {
        return mcdr::err("endRenderPass", "endRenderPass: null ctx");
    }
    if (!ctx->inRenderPass) return {};
    if (std::exchange(ctx->storageWritesPending, false)) TransitionBatch(*ctx).orderUav(nullptr);
    DBG_LOG_DEBUG("endRenderPass: ctx=%p", (void*)ctx);
    if (ctx->attachmentExit == AttachmentExit::Common) {
        if (const auto result = transitionAttachmentRanges(ctx, nullptr, true); !result) return result;
    }
    ctx->attachmentExit = AttachmentExit::Common;
#ifdef DX12_DEBUG_VERBOSE
    if (ctx->activeColorTargets.size() > 0) {
        for (Dx12Object* tex : ctx->activeColorTargets) {
            if (tex && tex->resource) {
                auto desc = tex->resource->GetDesc();
                DBG_LOG_DEBUG("endRenderPass colorAttach tex=%p dims=%ux%u fmt=%d touched=%d", (void*)tex,
                              (UINT)desc.Width, (UINT)desc.Height, (int)tex->dxgiFormat,
                              (int)std::distance(ctx->activeColorTargets.begin(),
                                  std::find(ctx->activeColorTargets.begin(),
                                      ctx->activeColorTargets.end(), tex)));
            }
        }
    }
#endif
    ctx->activeColorTargets.clear();
    ctx->activeColorTargetsTouched.clear();
    ctx->activeDepthTarget = nullptr;
    ctx->activeAttachmentRanges.clear();
    ctx->activePassRtvs.clear();
    ctx->additionalColorTarget = nullptr;
    ctx->additionalColorRtv = {};
    ctx->activePassDsv = {};
    ctx->activeMotionRtv = {};
    ctx->activeMotionTarget = nullptr;
    ctx->rasterMotionSelected = false;
    ctx->activePassBoundColorCount = UINT_MAX;
    ctx->inRenderPass = 0;
    invalidateGraphicsBindingReadCache(ctx);
    return {};
}

mcdr::Result<void*> createQueryPool(int size) {
    if (auto d = ensureDevice(); !d) return mcdr::err("createQueryPool", errorMessage(d.error()));
    if (size <= 0) {
        return mcdr::err("createQueryPool", "createQueryPool: size must be positive");
    }
    D3D12_QUERY_HEAP_DESC desc{};
    desc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    desc.Count = static_cast<UINT>(size);
    auto pool = std::make_unique<QueryPool>();
    if (FAILED(gCtx.device->CreateQueryHeap(&desc, IID_PPV_ARGS(&pool->heap)))) {
        return mcdr::err("createQueryPool", "createQueryPool: CreateQueryHeap failed");
    }
    pool->size = size;
    return pool.release();
}

void destroyQueryPool(QueryPool* pool) { delete pool; }

mcdr::Result<void> writeTimestampToPool(CommandContext* ctx, QueryPool* pool, int index) {
    if (!ctx || !ctx->listOpen) {
        return mcdr::err("writeTimestampToPool", "writeTimestampToPool: no open command list");
    }
    if (!pool || index < 0 || index >= pool->size) {
        return mcdr::err("writeTimestampToPool", "writeTimestampToPool: invalid index");
    }
    ctx->commandList->EndQuery(pool->heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, static_cast<UINT>(index));
    return {};
}

mcdr::Result<void> readQueryValue(QueryPool* pool, int index, long long& out) {
    return resolveQuery(pool, index, 1, &out);
}

mcdr::Result<void> readQueryValues(QueryPool* pool, int start, int count, long long* out) {
    return resolveQuery(pool, start, count, out);
}

unsigned long long getTimestampFrequency() { return gCtx.timestampFrequency; }

namespace {

D3D12_BLEND toD3d12BlendFactor(uint8_t f) {
    switch (f) {
        case 0: return D3D12_BLEND_BLEND_FACTOR;
        case 1: return D3D12_BLEND_BLEND_FACTOR;
        case 2: return D3D12_BLEND_DEST_ALPHA;
        case 3: return D3D12_BLEND_DEST_COLOR;
        case 4: return D3D12_BLEND_ONE;
        case 5: return D3D12_BLEND_INV_BLEND_FACTOR;
        case 6: return D3D12_BLEND_INV_BLEND_FACTOR;
        case 7: return D3D12_BLEND_INV_DEST_ALPHA;
        case 8: return D3D12_BLEND_INV_DEST_COLOR;
        case 9: return D3D12_BLEND_INV_SRC_ALPHA;
        case 10: return D3D12_BLEND_INV_SRC_COLOR;
        case 11: return D3D12_BLEND_SRC_ALPHA;
        case 12: return D3D12_BLEND_SRC_ALPHA_SAT;
        case 13: return D3D12_BLEND_SRC_COLOR;
        case 14: return D3D12_BLEND_ZERO;
        default: return D3D12_BLEND_ONE;
    }
}

D3D12_BLEND_OP toD3d12BlendOp(uint8_t op) {
    switch (op) {
        case 0: return D3D12_BLEND_OP_ADD;
        case 1: return D3D12_BLEND_OP_SUBTRACT;
        case 2: return D3D12_BLEND_OP_REV_SUBTRACT;
        case 3: return D3D12_BLEND_OP_MIN;
        case 4: return D3D12_BLEND_OP_MAX;
        default: return D3D12_BLEND_OP_ADD;
    }
}

D3D12_COMPARISON_FUNC toD3d12Compare(uint8_t c) {
    switch (c) {
        case 0: return D3D12_COMPARISON_FUNC_ALWAYS;
        case 1: return D3D12_COMPARISON_FUNC_LESS;
        case 2: return D3D12_COMPARISON_FUNC_LESS_EQUAL;
        case 3: return D3D12_COMPARISON_FUNC_EQUAL;
        case 4: return D3D12_COMPARISON_FUNC_NOT_EQUAL;
        case 5: return D3D12_COMPARISON_FUNC_GREATER_EQUAL;
        case 6: return D3D12_COMPARISON_FUNC_GREATER;
        case 7: return D3D12_COMPARISON_FUNC_NEVER;
        default: return D3D12_COMPARISON_FUNC_ALWAYS;
    }
}

D3D12_PRIMITIVE_TOPOLOGY_TYPE toTopologyType(int t) {
    switch (t) {
        case 0:
        case 1:
        case 2: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
        case 3: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
        default: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    }
}

D3D12_PRIMITIVE_TOPOLOGY toPrimitiveTopology(int t) {
    switch (t) {
        case 0:
        case 1: return D3D_PRIMITIVE_TOPOLOGY_LINELIST;
        case 2: return D3D_PRIMITIVE_TOPOLOGY_LINESTRIP;
        case 3: return D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
        case 4: return D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        case 5: return D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
        case 6: return D3D_PRIMITIVE_TOPOLOGY_TRIANGLEFAN;
        case 7: return D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        default: return D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    }
}

}

bool ensureComputeHeap(CommandContext* ctx, UINT required) {
    if (!ctx || required == 0) return false;
    if (ctx->resourceComputeHeap && ctx->resourceComputeNext <= ctx->resourceComputeCapacity
        && required <= ctx->resourceComputeCapacity - ctx->resourceComputeNext) {
        return true;
    }
    const UINT oldCapacity = ctx->resourceComputeCapacity;
    if (required > UINT_MAX - ctx->resourceComputeNext) return false;
    const UINT requested = ctx->resourceComputeNext + required;
    const UINT doubled = oldCapacity <= UINT_MAX / 2 ? oldCapacity * 2u : UINT_MAX;
    const UINT capacity = std::max(requested, std::max(64u, doubled));
    if (capacity == UINT_MAX) return false;
    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heapDesc.NumDescriptors = capacity;
    heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ComPtr<ID3D12DescriptorHeap> page;
    if (FAILED(gCtx.device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(page.GetAddressOf())))) {
        return false;
    }
    if (ctx->resourceComputeHeap)
        ctx->recordingLeases[ctx->currentListSlot].push_back(
            std::make_shared<ComPtr<ID3D12DescriptorHeap>>(ctx->resourceComputeHeap));
    ctx->descriptorHeaps[ctx->currentListSlot].compute = page;
    ctx->resourceComputeHeap = page;
    ctx->resourceComputeCapacity = capacity;
    ctx->resourceComputeNext = 0;
    return true;
}

D3D12_CPU_DESCRIPTOR_HANDLE computeHeapCpu(CommandContext* ctx, UINT slot) {
    D3D12_CPU_DESCRIPTOR_HANDLE h = ctx->resourceComputeHeap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<SIZE_T>(slot)
        * gCtx.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return h;
}

D3D12_GPU_DESCRIPTOR_HANDLE computeHeapGpu(CommandContext* ctx, UINT slot) {
    D3D12_GPU_DESCRIPTOR_HANDLE h = ctx->resourceComputeHeap->GetGPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<UINT64>(slot)
        * gCtx.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return h;
}

mcdr::Result<void*> createComputePipeline(const void* dxil, int32_t dxilSize) {
    if (auto d = ensureDevice(); !d) return mcdr::err("createComputePipeline", errorMessage(d.error()));
    if (dxil == nullptr || dxilSize <= 0) {
        return mcdr::err("createComputePipeline", "createComputePipeline: empty DXIL bytecode");
    }

    D3D12_DESCRIPTOR_RANGE uavRange{};
    uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uavRange.NumDescriptors = 1;
    uavRange.BaseShaderRegister = 0;
    uavRange.RegisterSpace = 0;
    uavRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable.NumDescriptorRanges = 1;
    params[0].DescriptorTable.pDescriptorRanges = &uavRange;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants.ShaderRegister = 0;
    params[1].Constants.RegisterSpace = 0;
    params[1].Constants.Num32BitValues = 8;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rsDesc{};
    rsDesc.NumParameters = 2;
    rsDesc.pParameters = params;
    rsDesc.NumStaticSamplers = 0;
    rsDesc.pStaticSamplers = nullptr;
    rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    ComPtr<ID3DBlob> rsBlob, rsErr;
    HRESULT hr = D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1_0, &rsBlob, &rsErr);
    if (FAILED(hr)) {
        return mcdr::err("createComputePipeline",
                         "createComputePipeline: D3D12SerializeRootSignature hr=0x" + formatBackendResult(
                             hr));
    }

    auto obj = std::make_unique<Dx12Object>();
    obj->kind = Dx12Object::Kind::ComputePipeline;
    obj->size = dxilSize;
    hr = gCtx.device->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
                                          IID_PPV_ARGS(&obj->computeRootSignature));
    if (FAILED(hr)) {
        return mcdr::err("createComputePipeline",
                         "createComputePipeline: CreateRootSignature hr=0x" + formatBackendResult(hr));
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = obj->computeRootSignature.Get();
    psoDesc.CS.pShaderBytecode = dxil;
    psoDesc.CS.BytecodeLength = static_cast<SIZE_T>(dxilSize);
    psoDesc.NodeMask = 0;
    psoDesc.CachedPSO.pCachedBlob = nullptr;
    psoDesc.CachedPSO.CachedBlobSizeInBytes = 0;
    psoDesc.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;
    hr = gCtx.device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&obj->computePipelineState));
    if (FAILED(hr)) {
        std::string text = "createComputePipeline: CreateComputePipelineState hr=" + formatBackendResult(hr);
        char magic[5] = {0, 0, 0, 0, 0};
        if (dxilSize >= 4) {
            std::memcpy(magic, dxil, 4);
        }
        char headText[128];
        std::snprintf(headText, sizeof(headText),
                      " dxil=%d magic=[%c%c%c%c] rootSig=%p", dxilSize, magic[0], magic[1], magic[2],
                      magic[3], static_cast<void*>(psoDesc.pRootSignature));
        text += headText;
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET
            || hr == DXGI_ERROR_DEVICE_HUNG) {
            text += " — " + deviceStatusText();
        }
        dumpInfoQueueMessages();
        return mcdr::err("createComputePipeline", text);
    }

    dbgLogInfo(
        "createComputePipeline: PSO handle=%p dxil=%d bytes (descriptor table u0 + 8 root constants b0)",
        reinterpret_cast<void*>(obj.get()), dxilSize);
    return obj.release();
}

int dispatchCompute(CommandContext* ctx, Dx12Object* pipeline, Dx12Object* uavTexture,
                    const int32_t* constants, int32_t constantCount, int32_t x, int32_t y, int32_t z) {
    if (ctx == nullptr || !ctx->commandList || !ctx->listOpen) {
        dbgLogError("dispatchCompute: called without an open command list");
        return -2;
    }
    if (pipeline == nullptr || pipeline->kind != Dx12Object::Kind::ComputePipeline
        || !pipeline->computePipelineState || !pipeline->computeRootSignature) {
        dbgLogError("dispatchCompute: handle is not a compute pipeline");
        return 0;
    }
    if (uavTexture == nullptr || uavTexture->kind != Dx12Object::Kind::Texture
        || !uavTexture->resource) {
        dbgLogError("dispatchCompute: UAV target is not a texture");
        return 0;
    }
    if ((uavTexture->usage & 32) == 0) {
        dbgLogError("dispatchCompute: texture lacks usage bit 32 (ALLOW_UNORDERED_ACCESS), usage=0x%x",
                    uavTexture->usage);
        return 0;
    }
    if (x <= 0 || y <= 0 || z <= 0) {
        dbgLogError("dispatchCompute: invalid thread-group counts %d,%d,%d", x, y, z);
        return 0;
    }
    constexpr int32_t kMaxConstants = 8;
    if (constantCount < 0 || constantCount > kMaxConstants
        || (constantCount > 0 && constants == nullptr)) {
        dbgLogError("dispatchCompute: constantCount %d out of range (0..%d)", constantCount, kMaxConstants);
        return 0;
    }

    ID3D12GraphicsCommandList* list = ctx->commandList;
    if (!ensureComputeHeap(ctx, 1)) {
        return 0;
    }
    const UINT uavSlot = ctx->resourceComputeNext++;
    const D3D12_CPU_DESCRIPTOR_HANDLE uavCpu = computeHeapCpu(ctx, uavSlot);
    const D3D12_GPU_DESCRIPTOR_HANDLE uavGpu = computeHeapGpu(ctx, uavSlot);
    D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
    uavDesc.Format = uavTexture->dxgiFormat;
    uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uavDesc.Texture2D.MipSlice = 0;
    uavDesc.Texture2D.PlaneSlice = 0;
    frame_calls::createUnorderedAccessView(gCtx.device, uavTexture->resource.Get(), nullptr, &uavDesc, uavCpu);

    transitionTextureTo(ctx, uavTexture, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    frame_calls::setPipelineState(list, pipeline->computePipelineState.Get());
    list->SetComputeRootSignature(pipeline->computeRootSignature.Get());
    ID3D12DescriptorHeap* heaps[1] = {ctx->resourceComputeHeap.Get()};
    frame_calls::setDescriptorHeaps(list, 1, heaps);
    frame_calls::setComputeRootDescriptorTable(list, 0, uavGpu);
    if (constantCount > 0) {
        list->SetComputeRoot32BitConstants(1, static_cast<UINT>(constantCount), constants, 0);
    }
    frame_calls::dispatch(list, static_cast<UINT>(x), static_cast<UINT>(y), static_cast<UINT>(z));
    transitionTextureTo(ctx, uavTexture, D3D12_RESOURCE_STATE_COMMON);
    restoreDrawHeap(ctx);
    return 1;
}

mcdr::Result<void*> createComputePipelineShadingRate(const void* dxil, int32_t dxilSize) {
    if (auto d = ensureDevice(); !d) return mcdr::err("createComputePipelineShadingRate",
                                                      errorMessage(d.error()));
    if (dxil == nullptr || dxilSize <= 0) {
        return mcdr::err("createComputePipelineShadingRate",
                         "createComputePipelineShadingRate: empty DXIL bytecode");
    }

    D3D12_DESCRIPTOR_RANGE ranges[4]{};
    D3D12_ROOT_PARAMETER params[5]{};
    for (UINT index = 0; index < 4; ++index) {
        auto& range = ranges[index];
        range.RangeType = index < 3 ? D3D12_DESCRIPTOR_RANGE_TYPE_SRV : D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        range.NumDescriptors = 1;
        range.BaseShaderRegister = index < 3 ? index : 0;
        params[index].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[index].DescriptorTable = {1, &range};
    }
    params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[4].Constants.Num32BitValues = 8;

    D3D12_ROOT_SIGNATURE_DESC rsDesc{};
    rsDesc.NumParameters = 5;
    rsDesc.pParameters = params;
    rsDesc.NumStaticSamplers = 0;
    rsDesc.pStaticSamplers = nullptr;
    rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    ComPtr<ID3DBlob> rsBlob, rsErr;
    HRESULT hr = D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1_0, &rsBlob, &rsErr);
    if (FAILED(hr)) {
        return mcdr::err("createComputePipelineShadingRate",
                         "createComputePipelineShadingRate: D3D12SerializeRootSignature hr=0x" +
                         formatBackendResult(hr));
    }

    auto obj = std::make_unique<Dx12Object>();
    obj->kind = Dx12Object::Kind::ComputePipeline;
    obj->size = dxilSize;
    hr = gCtx.device->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
                                          IID_PPV_ARGS(&obj->computeRootSignature));
    if (FAILED(hr)) {
        return mcdr::err("createComputePipelineShadingRate",
                         "createComputePipelineShadingRate: CreateRootSignature hr=0x" + formatBackendResult(
                             hr));
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = obj->computeRootSignature.Get();
    psoDesc.CS.pShaderBytecode = dxil;
    psoDesc.CS.BytecodeLength = static_cast<SIZE_T>(dxilSize);
    psoDesc.NodeMask = 0;
    psoDesc.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;
    hr = gCtx.device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&obj->computePipelineState));
    if (FAILED(hr)) {
        std::string text =
            "createComputePipelineShadingRate: CreateComputePipelineState hr=0x" + formatBackendResult(hr);
        char head[96];
        std::snprintf(head, sizeof(head), " dxil=%d", dxilSize);
        text += head;
        dumpInfoQueueMessages();
        return mcdr::err("createComputePipelineShadingRate", text);
    }

    dbgLogInfo("createComputePipelineShadingRate: PSO handle=%p dxil=%d bytes (srv t0/t1/t2 + uav u0 + b0)",
               static_cast<void*>(obj.get()), dxilSize);
    return obj.release();
}

int dispatchComputeShadingRate(CommandContext* ctx, Dx12Object* pipeline, Dx12Object* srvDepth,
                               Dx12Object* srvMotion, Dx12Object* srvPrevious, Dx12Object* image,
                               const int32_t* constants, int32_t constantCount, int32_t x, int32_t y,
                               int32_t z) {
    if (ctx == nullptr || !ctx->commandList || !ctx->listOpen) {
        dbgLogError("dispatchComputeShadingRate: called without an open command list");
        return -2;
    }
    if (pipeline == nullptr || pipeline->kind != Dx12Object::Kind::ComputePipeline
        || !pipeline->computePipelineState || !pipeline->computeRootSignature) {
        dbgLogError("dispatchComputeShadingRate: handle is not a compute pipeline");
        return 0;
    }
    if (srvDepth == nullptr || srvMotion == nullptr || srvPrevious == nullptr || image == nullptr
        || !image->resource || image->kind != Dx12Object::Kind::Texture) {
        dbgLogError("dispatchComputeShadingRate: depth/motion/previous view or image missing");
        return 0;
    }
    if ((image->usage & 32) == 0) {
        dbgLogError("dispatchComputeShadingRate: image lacks usage bit 32, usage=0x%x", image->usage);
        return 0;
    }
    constexpr int32_t kMaxConstants = 8;
    if (constantCount < 0 || constantCount > kMaxConstants
        || (constantCount > 0 && constants == nullptr)) {
        dbgLogError("dispatchComputeShadingRate: constantCount %d out of range (0..%d)", constantCount,
                    kMaxConstants);
        return 0;
    }
    if (x <= 0 || y <= 0 || z <= 0) {
        dbgLogError("dispatchComputeShadingRate: invalid thread-group counts %d,%d,%d", x, y, z);
        return 0;
    }

    Dx12Object* views[]{srvDepth, srvMotion, srvPrevious};
    for (auto* view : views) {
        if (view->kind != Dx12Object::Kind::TextureView || !view->gpuHandle.ptr ||
            !view->sourceTexture || !view->sourceTexture->resource || view->sourceTexture == image)
            return 0;
    }
    if (!image->gpuHandle.ptr) return 0;
    retainObjectForRecording(ctx, pipeline);
    retainObjectForRecording(ctx, image);
    for (auto* view : views) retainObjectForRecording(ctx, view);
    ID3D12GraphicsCommandList* list = ctx->commandList;

    for (auto* view : views)
        transitionTextureTo(ctx, view->sourceTexture, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    transitionTextureTo(ctx, image, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    frame_calls::setPipelineState(list, pipeline->computePipelineState.Get());
    list->SetComputeRootSignature(pipeline->computeRootSignature.Get());
    ID3D12DescriptorHeap* heaps[]{gCtx.srvHeap.Get()};
    frame_calls::setDescriptorHeaps(list, 1, heaps);
    for (UINT index = 0; index < 3; ++index)
        frame_calls::setComputeRootDescriptorTable(list, index, views[index]->gpuHandle);
    frame_calls::setComputeRootDescriptorTable(list, 3, image->gpuHandle);
    if (constantCount > 0) {
        list->SetComputeRoot32BitConstants(4, static_cast<UINT>(constantCount), constants, 0);
    }
    frame_calls::dispatch(list, static_cast<UINT>(x), static_cast<UINT>(y), static_cast<UINT>(z));
    transitionTextureTo(ctx, image, D3D12_RESOURCE_STATE_COMMON);
    restoreDrawHeap(ctx);
    return 1;
}

mcdr::Result<void*> createShadingRateImage(int32_t width, int32_t height) {
    if (auto d = ensureDevice(); !d) return mcdr::err("createShadingRateImage", errorMessage(d.error()));
    if (!gCtx.caps.shadingRateImageSupported()) {
        return mcdr::err("createShadingRateImage", "createShadingRateImage: device is below VRS tier 2");
    }
    if (width <= 0 || height <= 0 || width > 4096 || height > 4096) {
        return mcdr::err("createShadingRateImage", "createShadingRateImage: bad tile dimensions");
    }
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = static_cast<UINT64>(width);
    desc.Height = static_cast<UINT>(height);
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_R8_UINT;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;

    auto obj = std::make_unique<Dx12Object>();
    obj->kind = Dx12Object::Kind::Texture;
    obj->usage = 38;
    obj->dxgiFormat = DXGI_FORMAT_R8_UINT;
    obj->size = static_cast<long long>(width) * height;
    HRESULT hr = frame_calls::createCommittedResource(gCtx.device, &heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                      D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                      IID_PPV_ARGS(&obj->resource));
    if (FAILED(hr)) {
        return mcdr::err("createShadingRateImage",
                         "createShadingRateImage: CreateCommittedResource hr=0x" + formatBackendResult(hr));
    }
    const auto layout = describeTexture(obj->resource->GetDesc());
    if (!layout) return std::unexpected(layout.error());
    obj->textureLayout = *layout;
    if (auto result = createStorageUav(*obj); !result) return std::unexpected(result.error());
    dbgLogInfo("createShadingRateImage: handle=%p %dx%d tiles (tile=%u)", static_cast<void*>(obj.get()),
               width, height, gCtx.caps.shadingRateImageTileSize);
    return obj.release();
}

namespace {
void setCommandShadingRateImage(CommandContext* ctx, ID3D12GraphicsCommandList5* list5, Dx12Object* image) {
    if (image == nullptr) {
        list5->RSSetShadingRateImage(nullptr);
        if (ctx->shadingRateImageBound != nullptr && ctx->shadingRateImageBound->resource) {
            transitionTo(ctx, ctx->shadingRateImageBound->resource.Get(),
                         D3D12_RESOURCE_STATE_SHADING_RATE_SOURCE, D3D12_RESOURCE_STATE_COMMON);
            ctx->shadingRateImageBound = nullptr;
        }
        return;
    }
    if (ctx->shadingRateImageBound != nullptr && ctx->shadingRateImageBound != image
        && ctx->shadingRateImageBound->resource) {
        transitionTo(ctx, ctx->shadingRateImageBound->resource.Get(),
                     D3D12_RESOURCE_STATE_SHADING_RATE_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        ctx->shadingRateImageBound = nullptr;
    }
    retainObjectForRecording(ctx, image);
    transitionTo(ctx, image->resource.Get(), D3D12_RESOURCE_STATE_COMMON,
                 D3D12_RESOURCE_STATE_SHADING_RATE_SOURCE);
    ctx->shadingRateImageBound = image;
    list5->RSSetShadingRateImage(image->resource.Get());
    static bool logged = false;
    if (!logged) {
        logged = true;
        dbgLogInfo("setShadingRateImage: RSSetShadingRateImage bound");
    }
}
}

int setShadingRateImage(CommandContext* ctx, Dx12Object* image) {
    if (ctx == nullptr || !ctx->commandList || !ctx->listOpen) {
        dbgLogError("setShadingRateImage: called without an open command list");
        return -2;
    }
    if (image && (image->kind != Dx12Object::Kind::Texture || !image->resource)) {
        dbgLogError("setShadingRateImage: handle is not a texture");
        return -1;
    }
    if (!gCtx.caps.shadingRateImageSupported()) return 0;
    ComPtr<ID3D12GraphicsCommandList5> list5;
    if (FAILED(ctx->commandList->QueryInterface(IID_PPV_ARGS(&list5))) || !list5) {
        dbgLogWarn("setShadingRateImage: command list is not ID3D12GraphicsCommandList5");
        return 0;
    }
    setCommandShadingRateImage(ctx, list5.Get(), image);
    return 1;
}

namespace {

mcdr::Result<ComPtr<ID3D12RootSignature>> ordinaryGraphicsRootSignature() {
    const std::scoped_lock lock(gDeviceInitMutex);
    if (gCtx.ordinaryGraphicsRoot) return gCtx.ordinaryGraphicsRoot;

    std::array<D3D12_ROOT_PARAMETER1, kOrdinaryPushConstants + 1> parameters{};
    for (UINT index = 0; index < kOrdinaryRootCbvs; ++index) {
        auto& parameter = parameters[index];
        parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        parameter.Descriptor = {index, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
        parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    const D3D12_DESCRIPTOR_RANGE1 extraCbvs{
        D3D12_DESCRIPTOR_RANGE_TYPE_CBV, kOrdinaryBindings - kOrdinaryRootCbvs,
        kOrdinaryRootCbvs, 0,
        D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE, 0};
    auto& extra = parameters[kOrdinaryExtraCbvs];
    extra.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    extra.DescriptorTable = {1, &extraCbvs};
    extra.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    auto& indices = parameters[kOrdinarySrvIndices];
    indices.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    indices.Descriptor = {0, 2, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE};
    indices.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    auto& materialIndex = parameters[kOrdinaryMaterialIndex];
    materialIndex.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    materialIndex.Constants = {1, 2, 1};
    materialIndex.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    auto& push = parameters[kOrdinaryPushConstants];
    push.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    push.Constants = {0, 1, kOrdinaryPushDwords};
    push.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC description{};
    description.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    description.Desc_1_1 = {static_cast<UINT>(parameters.size()), parameters.data(), 0, nullptr,
                            D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
                            D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED |
                            D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED};
    ComPtr<ID3DBlob> bytes, diagnostics;
    HRESULT status = D3D12SerializeVersionedRootSignature(&description, &bytes, &diagnostics);
    if (FAILED(status))
        return mcdr::err("ordinaryGraphicsRootSignature", diagnostics
            ? static_cast<const char*>(diagnostics->GetBufferPointer()) : formatBackendResult(status));
    status = gCtx.device->CreateRootSignature(0, bytes->GetBufferPointer(), bytes->GetBufferSize(),
                                             IID_PPV_ARGS(&gCtx.ordinaryGraphicsRoot));
    if (FAILED(status)) return mcdr::err("ordinaryGraphicsRootSignature", formatBackendResult(status));
    return gCtx.ordinaryGraphicsRoot;
}

constexpr UINT kRootDescriptorDwords = 2;
constexpr UINT kTerrainConstantsDwords = 4;
constexpr UINT kTerrainConstantsRegister = 2;
constexpr UINT kIndexedArgumentBytes = sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);
constexpr UINT kTerrainIndexedArgumentBytes = kTerrainConstantsDwords * sizeof(UINT) + kIndexedArgumentBytes;
static_assert(kIndexedArgumentBytes == 20 && kTerrainIndexedArgumentBytes == 36);

struct RegisteredRootSignature {
    ComPtr<ID3D12RootSignature> root;
    UINT terrainConstantsParameter = UINT_MAX;
};

mcdr::Result<RegisteredRootSignature> registeredRootSignature(const PipelineDesc& desc,
                                                             D3D12_ROOT_SIGNATURE_FLAGS flags) {
    constexpr auto operation = "registeredRootSignature";
    std::vector<D3D12_ROOT_PARAMETER1> parameters;
    std::vector<D3D12_DESCRIPTOR_RANGE1> ranges;
    parameters.reserve(desc.bindings.size() * 2);
    ranges.reserve(desc.bindings.size() * 2);
    std::array<bool, 256> cbvs{};
    std::array<bool, 256> srvs{};
    std::array<bool, 256> uavs{};
    unsigned dwords = 0;
    RegisteredRootSignature result;
    const auto addTable = [&](D3D12_DESCRIPTOR_RANGE_TYPE type, UINT reg) {
        ranges.push_back({type, 1, reg, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0});
        auto& parameter = parameters.emplace_back();
        parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        parameter.DescriptorTable = {1, &ranges.back()};
        ++dwords;
    };
    for (const auto& binding : desc.bindings) {
        if (binding.type == MCDR_BINDING_TERRAIN_CONSTANTS_V1) {
            if (binding.reg != kTerrainConstantsRegister || result.terrainConstantsParameter != UINT_MAX ||
                flags != D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT || desc.inputElements.empty())
                return mcdr::err(operation, "Terrain constants require one indexed graphics binding at b2");
            if (std::exchange(cbvs[binding.reg], true)) return mcdr::err(operation, "Duplicate resource register");
            result.terrainConstantsParameter = static_cast<UINT>(parameters.size());
            auto& parameter = parameters.emplace_back();
            parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            parameter.Constants = {binding.reg, 0, kTerrainConstantsDwords};
            dwords += kTerrainConstantsDwords;
            continue;
        }
        if (binding.type > 5) return mcdr::err(operation, "Invalid binding type");
        const bool storage = binding.type == 3 || binding.type == 4;
        auto& occupied = storage ? uavs : binding.type == 0 ? cbvs : srvs;
        if (std::exchange(occupied[binding.reg], true)) return mcdr::err(operation, "Duplicate resource register");
        if (binding.type == 0 || binding.type == 4 || binding.type == 5) {
            auto& parameter = parameters.emplace_back();
            parameter.ParameterType = binding.type == 0 ? D3D12_ROOT_PARAMETER_TYPE_CBV :
                                      storage ? D3D12_ROOT_PARAMETER_TYPE_UAV : D3D12_ROOT_PARAMETER_TYPE_SRV;
            parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            parameter.Descriptor = {binding.reg, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
            dwords += kRootDescriptorDwords;
            continue;
        }
        addTable(storage ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV : D3D12_DESCRIPTOR_RANGE_TYPE_SRV, binding.reg);
        if (binding.type == 1) addTable(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, binding.reg);
    }
    if (dwords > D3D12_MAX_ROOT_COST) return mcdr::err(operation, "Root signature exceeds 64 DWORDs");

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC description{};
    description.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    description.Desc_1_1 = {static_cast<UINT>(parameters.size()), parameters.data(), 0, nullptr, flags};
    ComPtr<ID3DBlob> bytes, diagnostics;
    auto status = D3D12SerializeVersionedRootSignature(&description, &bytes, &diagnostics);
    if (FAILED(status))
        return mcdr::err(operation, diagnostics ? static_cast<const char*>(diagnostics->GetBufferPointer())
                                               : formatBackendResult(status));
    status = gCtx.device->CreateRootSignature(0, bytes->GetBufferPointer(), bytes->GetBufferSize(),
                                             IID_PPV_ARGS(&result.root));
    if (FAILED(status)) return mcdr::err(operation, formatBackendResult(status));
    return result;
}

}

mcdr::Result<void*> createComputePipelineDxil(const PipelineDesc& desc) {
    constexpr auto operation = "createComputePipelineDxil";
    if (auto device = ensureDevice(); !device) return std::unexpected(device.error());
    PipelineCreationLease creationLease;
    if (!creationLease) return mcdr::err(operation, "Device is closing");
    if (desc.vsBytes.empty() || !desc.psBytes.empty() || desc.hasDepth || desc.colorCount ||
        desc.rasterMotion || !desc.inputElements.empty() || desc.bindings.size() > kOrdinaryBindings)
        return mcdr::err(operation, "Invalid compute descriptor");
    auto root = registeredRootSignature(desc, D3D12_ROOT_SIGNATURE_FLAG_NONE);
    if (!root) return std::unexpected(root.error());
    auto pipeline = std::make_unique<Dx12Pipeline>();
    pipeline->rootSignature = std::move(root->root);
    D3D12_COMPUTE_PIPELINE_STATE_DESC state{};
    state.pRootSignature = pipeline->rootSignature.Get();
    state.CS = {desc.vsBytes.data(), desc.vsBytes.size()};
    const auto hr = gCtx.device->CreateComputePipelineState(&state, IID_PPV_ARGS(&pipeline->computeState));
    if (FAILED(hr)) return mcdr::err(operation, formatBackendResult(hr));
    pipeline->graphicsBindingLayoutKnown = true;
    for (const auto& binding : desc.bindings) {
        pipeline->graphicsBindingTypes.push_back(binding.type);
        pipeline->writesStorage |= binding.type == 3 || binding.type == 4;
    }
    return pipeline.release();
}

mcdr::Result<void*> createGraphicsPipeline(const PipelineDesc& desc) {
    if (auto d = ensureDevice(); !d) return mcdr::err("createGraphicsPipeline", errorMessage(d.error()));
    PipelineCreationLease creationLease;
    if (!creationLease) return mcdr::err("createGraphicsPipeline", "Device is closing");
    if (desc.colorCount < 0 || desc.colorCount > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT ||
        desc.colorTargets.size() < static_cast<size_t>(desc.colorCount)) {
        return mcdr::err("createGraphicsPipeline", "invalid color target count");
    }
    if (desc.rasterMotion) {
        if (desc.colorCount < 2 ||
            toDxgiFormat(desc.colorTargets[static_cast<size_t>(desc.colorCount) - 1].format) !=
            DXGI_FORMAT_R32G32B32A32_FLOAT ||
            desc.colorTargets[static_cast<size_t>(desc.colorCount) - 1].writeMask !=
            D3D12_COLOR_WRITE_ENABLE_ALL)
            return mcdr::err("createGraphicsPipeline",
                             "raster motion requires a world target and a final full RGBA32_FLOAT MRT");
        const auto& motion = desc.colorTargets[static_cast<size_t>(desc.colorCount) - 1];
        if (motion.blendEnabled) {
            if (motion.srcColor != 11 || motion.dstColor != 9 || motion.colorOp != 0 ||
                motion.srcAlpha != 11 || motion.dstAlpha != 9 || motion.alphaOp != 0)
                return mcdr::err("createGraphicsPipeline",
                                 "raster motion only supports source-alpha gated blending");
            D3D12_FEATURE_DATA_FORMAT_SUPPORT support{};
            support.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
            if (FAILED(
                gCtx.device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
                (support.Support1 & D3D12_FORMAT_SUPPORT1_BLENDABLE) == 0)
                return mcdr::err("createGraphicsPipeline",
                                 "RGBA32_FLOAT motion blending is unavailable on this device");
        }
    }

    const bool registered = desc.shaderSource == PipelineShaderSource::Dxil;
    if (desc.bindings.size() > kOrdinaryBindings || desc.pushConstantBytes > kOrdinaryPushDwords * sizeof(UINT) ||
        desc.pushConstantBytes % sizeof(UINT) != 0)
        return mcdr::err("createGraphicsPipeline", "binding count or root constants are out of range");
    if (registered && (desc.pushConstantBytes != 0 || desc.rasterMotion))
        return mcdr::err("createGraphicsPipeline", "DXIL graphics uses only declared resources");
    if (!registered && gCtx.caps.resourceBindingTier < D3D12_RESOURCE_BINDING_TIER_3)
        return mcdr::err("createGraphicsPipeline", "Bindless graphics requires resource binding tier 3");
    ComPtr<ID3D12RootSignature> rootSig;
    UINT terrainConstantsParameter = UINT_MAX;
    if (registered) {
        auto root = registeredRootSignature(desc, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);
        if (!root) return std::unexpected(root.error());
        rootSig = std::move(root->root);
        terrainConstantsParameter = root->terrainConstantsParameter;
    } else {
        if (std::ranges::any_of(desc.bindings, [](const auto& binding) {
                return binding.type == MCDR_BINDING_TERRAIN_CONSTANTS_V1;
            })) return mcdr::err("createGraphicsPipeline", "Terrain constants require a registered DXIL pipeline");
        auto root = ordinaryGraphicsRootSignature();
        if (!root) return std::unexpected(root.error());
        rootSig = std::move(*root);
    }
    std::vector<uint8_t> vsDxil, psDxil;
    if (!registered) {
        const auto smProfile = graphicsShaderModelProfile();
        if (smProfile.empty())
            return mcdr::err("createGraphicsPipeline", "Graphics shader profile is unavailable");
        const auto compile = [&](const std::vector<uint8_t>& bytes, std::string_view stage, auto& dxil)
            -> mcdr::Result<void> {
            const auto source = bindlessGraphicsHlsl(
                {reinterpret_cast<const char*>(bytes.data()), bytes.size()}, desc);
            if (!source) return std::unexpected(source.error());
            const std::string profile = std::string(stage) + smProfile;
            const auto result = compileHlslToDxil(*source, "main", profile, dxil);
            if (!result) return mcdr::err("createGraphicsPipeline", profile + " (DXC): " +
                                          firstLine(result.error().message));
            return {};
        };
        if (const auto result = compile(desc.vsBytes, "vs_", vsDxil); !result)
            return std::unexpected(result.error());
        if (const auto result = compile(desc.psBytes, "ps_", psDxil); !result)
            return std::unexpected(result.error());
    }
    const auto& vsCode = registered ? desc.vsBytes : vsDxil;
    const auto& psCode = registered ? desc.psBytes : psDxil;

    std::vector<D3D12_INPUT_ELEMENT_DESC> inputLayout;
    inputLayout.reserve(desc.inputElements.size());
    std::vector<std::string> semanticStore;
    semanticStore.reserve(desc.inputElements.size());
    struct VertexSemantic {
        std::string_view name;
        UINT index;
    };
    const auto parseSemantic = [](const PipelineDesc::InputElement& element) -> std::optional<VertexSemantic> {
        const std::string_view name = element.semanticName;
        if (name.empty()) return VertexSemantic{"TEXCOORD", static_cast<UINT>(element.location)};
        const size_t lastNonDigit = name.find_last_not_of("0123456789");
        if (lastNonDigit == std::string_view::npos) return VertexSemantic{"", 0};
        const size_t suffixStart = lastNonDigit + 1;
        int index = 0;
        if (suffixStart < name.size()) {
            const auto parsed = std::from_chars(name.data() + suffixStart, name.data() + name.size(), index);
            if (parsed.ec != std::errc{}) return std::nullopt;
        }
        return VertexSemantic{name.substr(0, suffixStart), static_cast<UINT>(index)};
    };
    for (const PipelineDesc::InputElement& el : desc.inputElements) {
        D3D12_INPUT_ELEMENT_DESC ie{};
        const auto semantic = parseSemantic(el);
        if (!semantic) {
            return mcdr::err("createGraphicsPipeline",
                             "vertex semantic index out of range: " + el.semanticName);
        }
        semanticStore.emplace_back(semantic->name);
        ie.SemanticName = semanticStore.back().c_str();
        ie.SemanticIndex = semantic->index;
        ie.Format = toDxgiVertexFormat(el.format);
        ie.InputSlot = static_cast<UINT>(el.binding);
        ie.AlignedByteOffset = static_cast<UINT>(el.offset);
        if (el.stepRate > 0) {
            ie.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA;
            ie.InstanceDataStepRate = static_cast<UINT>(el.stepRate);
        } else {
            ie.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
            ie.InstanceDataStepRate = 0;
        }
        inputLayout.push_back(ie);
    }
    auto ordinalByteSize = [](int ord) -> UINT {
        switch (ord) {
            case 36: return 12u;
            case 37: return 12u;
            case 45: return 8u;
            case 46: return 12u;
            case 47: return 16u;
            case 44: return 4u;
            case 40: return 2u;
            case 41: return 4u;
            case 42: return 8u;
            case 43: return 8u;
            case 48: return 4u;
            case 49: return 4u;
            case 50: return 4u;
            case 0: return 1u;
            case 1: return 1u;
            case 2: return 2u;
            case 3: return 2u;
            case 4: return 4u;
            case 5: return 4u;
            case 6: return 4u;
            case 7: return 4u;
            case 8: return 2u;
            case 9: return 2u;
            case 10: return 4u;
            case 11: return 4u;
            case 12: return 8u;
            case 13: return 8u;
            case 14: return 8u;
            case 15: return 8u;
            case 16: return 1u;
            case 17: return 1u;
            case 18: return 2u;
            case 19: return 2u;
            case 20: return 4u;
            case 21: return 4u;
            case 22: return 4u;
            case 23: return 4u;
            case 24: return 2u;
            case 25: return 2u;
            case 26: return 4u;
            case 27: return 4u;
            case 28: return 8u;
            case 29: return 8u;
            case 30: return 8u;
            case 31: return 8u;
            case 32: return 4u;
            case 33: return 4u;
            case 34: return 8u;
            case 35: return 8u;
            case 38: return 16u;
            case 39: return 16u;
            case 51: return 4u;
            case 52: return 4u;
            case 53: return 4u;
            case 54: return 2u;
            default: return 4u;
        }
    };
    std::array<UINT, kGraphicsVertexSlotCount> vertexStrides{};
    for (const PipelineDesc::InputElement& el : desc.inputElements) {
        const auto slot = static_cast<UINT>(el.binding);
        if (slot >= vertexStrides.size()) continue;
        const UINT end = static_cast<UINT>(el.offset) + ordinalByteSize(el.format);
        const UINT candidate = el.stride > 0 ? static_cast<UINT>(el.stride) : end;
        vertexStrides[slot] = std::max(vertexStrides[slot], candidate);
    }

    D3D12_BLEND_DESC blend{};
    blend.AlphaToCoverageEnable = FALSE;
    blend.IndependentBlendEnable = TRUE;
    int numRT = 0;
    for (int i = 0; i < desc.colorCount; ++i) {
        const PipelineDesc::ColorTarget& ct = desc.colorTargets[static_cast<size_t>(i)];
        if (ct.format < 0) continue;
        numRT = i + 1;
        D3D12_RENDER_TARGET_BLEND_DESC& rt = blend.RenderTarget[i];
        rt.BlendEnable = ct.blendEnabled;
        rt.LogicOpEnable = FALSE;
        rt.SrcBlend = toD3d12BlendFactor(ct.srcColor);
        rt.DestBlend = toD3d12BlendFactor(ct.dstColor);
        rt.BlendOp = toD3d12BlendOp(ct.colorOp);
        rt.SrcBlendAlpha = toD3d12BlendFactor(ct.srcAlpha);
        rt.DestBlendAlpha = toD3d12BlendFactor(ct.dstAlpha);
        rt.BlendOpAlpha = toD3d12BlendOp(ct.alphaOp);
        rt.LogicOp = D3D12_LOGIC_OP_NOOP;
        rt.RenderTargetWriteMask = ct.writeMask;
    }

    D3D12_RASTERIZER_DESC rs{};
    rs.FillMode = (desc.polygonMode == 1) ? D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
    rs.CullMode = desc.cullEnabled ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE;
    rs.FrontCounterClockwise = TRUE;
    rs.DepthBias = 0;
    rs.DepthBiasClamp = 0.0f;
    rs.SlopeScaledDepthBias = 0.0f;
    rs.DepthClipEnable = TRUE;
    rs.MultisampleEnable = FALSE;
    rs.AntialiasedLineEnable = FALSE;
    rs.ForcedSampleCount = 0;
    rs.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;

    auto pipeline = std::make_unique<Dx12Pipeline>();
    pipeline->rootSignature = rootSig;
    if (terrainConstantsParameter != UINT_MAX) {
        std::array<D3D12_INDIRECT_ARGUMENT_DESC, 2> arguments{};
        arguments[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
        arguments[0].Constant = {terrainConstantsParameter, 0, kTerrainConstantsDwords};
        arguments[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
        D3D12_COMMAND_SIGNATURE_DESC signature{};
        signature.ByteStride = kTerrainIndexedArgumentBytes;
        signature.NumArgumentDescs = static_cast<UINT>(arguments.size());
        signature.pArgumentDescs = arguments.data();
        const auto status = gCtx.device->CreateCommandSignature(
            &signature, rootSig.Get(), IID_PPV_ARGS(&pipeline->terrainIndexedSignature));
        if (FAILED(status)) return mcdr::err("createTerrainIndexedSignature", formatBackendResult(status));
    }
    pipeline->ordinaryBindless = !registered;
    pipeline->registeredGraphics = registered;
    pipeline->shaderGeneration = allocateGraphicsPipelineGeneration();
    if (!pipeline->shaderGeneration)
        return mcdr::err("createGraphicsPipeline", "Graphics shader generation exhausted");
    pipeline->graphicsBindingLayoutKnown = true;
    for (const auto& binding : desc.bindings) {
        pipeline->graphicsBindingTypes.push_back(binding.type);
        pipeline->graphicsBindingRegisters.push_back(binding.reg);
        pipeline->writesStorage |= binding.type == 3 || binding.type == 4;
    }
    pipeline->pushConstantBytes = desc.pushConstantBytes;
    pipeline->pushConstantParam = desc.pushConstantBytes ? kOrdinaryPushConstants : UINT_MAX;
    pipeline->topology = desc.topology;
    pipeline->rasterMotion = desc.rasterMotion;
    pipeline->rasterMotionWritesWorldColor = false;
    const int worldColorCount = desc.colorCount - (desc.rasterMotion ? 1 : 0);
    for (int targetIndex = 0; targetIndex < worldColorCount; ++targetIndex) {
        const auto& target = desc.colorTargets[static_cast<size_t>(targetIndex)];
        if (target.format >= 0 && target.writeMask != 0) pipeline->rasterMotionWritesWorldColor = true;
    }
    pipeline->colorTargetCount = static_cast<UINT>(numRT);
    pipeline->colorTargetFormats.reserve(static_cast<size_t>(numRT));
    for (int index = 0; index < numRT; ++index) {
        const auto format = desc.colorTargets[static_cast<size_t>(index)].format;
        pipeline->colorTargetFormats.push_back(format < 0 ? DXGI_FORMAT_UNKNOWN : toDxgiFormat(format));
    }
    pipeline->depthTargetFormat = desc.hasDepth ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_UNKNOWN;

    pipeline->vertexStrides = vertexStrides;

    auto buildPso = [&](DXGI_FORMAT dsvFormat, bool depthEnable, D3D12_DEPTH_WRITE_MASK depthWrite,
                        D3D12_COMPARISON_FUNC depthFunc,
                        ComPtr<ID3D12PipelineState>& out) -> mcdr::Result<void> {
        D3D12_DEPTH_STENCIL_DESC ds{};
        ds.DepthEnable = depthEnable;
        ds.DepthWriteMask = depthWrite;
        ds.DepthFunc = depthFunc;
        ds.StencilEnable = FALSE;
        ds.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
        ds.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;

        D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
        pso.pRootSignature = rootSig.Get();
        pso.VS = {vsCode.data(), vsCode.size()};
        pso.PS = {psCode.data(), psCode.size()};
        pso.InputLayout.NumElements = static_cast<UINT>(inputLayout.size());
        pso.InputLayout.pInputElementDescs = inputLayout.empty() ? nullptr : inputLayout.data();
        pso.BlendState = blend;
        pso.RasterizerState = rs;
        pso.DepthStencilState = ds;
        pso.PrimitiveTopologyType = toTopologyType(desc.topology);
        pso.NumRenderTargets = static_cast<UINT>(numRT);
        for (int i = 0; i < desc.colorCount; ++i) {
            const PipelineDesc::ColorTarget& ct = desc.colorTargets[static_cast<size_t>(i)];
            pso.RTVFormats[i] = ct.format < 0 ? DXGI_FORMAT_UNKNOWN : toDxgiFormat(ct.format);
        }
        pso.DSVFormat = dsvFormat;
        pso.SampleDesc.Count = 1;
        pso.SampleDesc.Quality = 0;
        pso.SampleMask = UINT_MAX;
        ++gStatPsoCreate;
        HRESULT h = gCtx.device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&out));
        if (FAILED(h)) {
            dbgLogDebug("D3D12 validation messages:");
            if (gCtx.infoQueue) {
                UINT64 count = gCtx.infoQueue->GetNumStoredMessages();
                dbgLogDebug("  InfoQueue stored=%llu", static_cast<unsigned long long>(count));
                UINT64 start = count > 64 ? count - 64 : 0;
                for (UINT64 i = start; i < count; ++i) {
                    SIZE_T len = 0;
                    if (FAILED(gCtx.infoQueue->GetMessage(static_cast<UINT>(i), nullptr, &len))) continue;
                    std::vector<char> buf(len > 0 ? len : 1);
                    auto msg = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
                    if (SUCCEEDED(gCtx.infoQueue->GetMessage(static_cast<UINT>(i), msg, &len))) {
                        auto sev = "?";
                        switch (msg->Severity) {
                            case D3D12_MESSAGE_SEVERITY_CORRUPTION: sev = "CORRUPTION";
                                break;
                            case D3D12_MESSAGE_SEVERITY_ERROR: sev = "ERROR";
                                break;
                            case D3D12_MESSAGE_SEVERITY_WARNING: sev = "WARNING";
                                break;
                            default: break;
                        }
                        dbgLogDebug("  [%s] %s", sev, msg->pDescription ? msg->pDescription : "");
                    }
                }
            }
            return mcdr::err("createGraphicsPipeline",
                             "createGraphicsPipeline: CreateGraphicsPipelineState hr=" + formatBackendResult(
                                 h));
        }
        return {};
    };

    D3D12_DEPTH_WRITE_MASK depthWrite =
        (desc.hasDepth && desc.depthWrite) ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;

    bool wDepthEnable = desc.hasDepth;
    D3D12_COMPARISON_FUNC wDepthFunc = desc.hasDepth
                                           ? toD3d12Compare(static_cast<uint8_t>(desc.depthCompareOp))
                                           : D3D12_COMPARISON_FUNC_ALWAYS;
    pipeline->depthWriteCanRemoveOcclusion = depthWriteCanRemoveOcclusion(depthWrite, wDepthFunc);
    auto wDepthPso = buildPso(DXGI_FORMAT_D32_FLOAT, wDepthEnable, depthWrite, wDepthFunc,
                              pipeline->withDepth);
    if (!wDepthPso) return std::unexpected<mcdr::Error>(std::move(wDepthPso.error()));
    auto noDepthPso = buildPso(DXGI_FORMAT_UNKNOWN, false, D3D12_DEPTH_WRITE_MASK_ZERO,
                               D3D12_COMPARISON_FUNC_ALWAYS, pipeline->withoutDepth);
    if (!noDepthPso) return std::unexpected<mcdr::Error>(std::move(noDepthPso.error()));
    return pipeline.release();
}

mcdr::Result<void> pushGraphicsConstants(void* rawContext, const void* data, uint32_t byteSize) {
    auto* context = static_cast<CommandContext*>(rawContext);
    if (!context || !context->listOpen || !context->currentPipeline || !data || byteSize == 0 ||
        byteSize != context->currentPipeline->pushConstantBytes || byteSize > 128 || byteSize % 4 != 0 ||
        context->currentPipeline->pushConstantParam == UINT_MAX) {
        return mcdr::err("pushGraphicsConstants", "invalid context, active pipeline, or constant byte size");
    }
    if (const auto ready = ensureGraphicsState(context); !ready) return std::unexpected(ready.error());
    if (context->graphicsDrawState.pushConstantsValid &&
        context->graphicsDrawState.pushRoot == context->currentPipeline->rootSignature.Get() &&
        context->graphicsDrawState.pushConstantBytes == byteSize &&
        std::memcmp(context->graphicsDrawState.pushConstants.data(), data, byteSize) == 0)
        return {};
    context->commandList->SetGraphicsRoot32BitConstants(context->currentPipeline->pushConstantParam,
                                                        byteSize / 4, data, 0);
    std::memcpy(context->graphicsDrawState.pushConstants.data(), data, byteSize);
    context->graphicsDrawState.pushConstantBytes = byteSize;
    context->graphicsDrawState.pushRoot = context->currentPipeline->rootSignature.Get();
    context->graphicsDrawState.pushConstantsValid = true;
    return {};
}

void destroyPipeline(Dx12Pipeline* pipeline) {
    DBG_LOG_DEBUG("destroyPipeline: pso=%p", (void*)pipeline);
    if (pipeline && pipeline->lifetimeReferences.fetch_sub(1, std::memory_order_acq_rel) == 1) delete
        pipeline;
    DBG_LOG_DEBUG("destroyPipeline: done");
}

uint64_t allocateGraphicsPipelineGeneration() {
    static std::atomic<uint64_t> nextGeneration{1};
    auto generation = nextGeneration.load(std::memory_order_relaxed);
    do {
        if (generation == UINT64_MAX) return 0;
    } while (!nextGeneration.compare_exchange_weak(generation, generation + 1, std::memory_order_relaxed));
    return generation;
}

mcdr::Result<void> setPipeline(CommandContext* ctx, Dx12Pipeline* pipeline, bool hasDepth) {
    if (!ctx || !ctx->listOpen) {
        return mcdr::err("setPipeline", "setPipeline: no open command list");
    }
    if (!pipeline || pipeline->computeState) {
        return mcdr::err("setPipeline", "Expected a graphics pipeline");
    }
    ID3D12PipelineState* pso = hasDepth ? pipeline->withDepth.Get() : pipeline->withoutDepth.Get();
    if (!pso) pso = pipeline->withDepth.Get();
    if (!pipeline->rootSignature) {
        return mcdr::err("setPipeline", "setPipeline: null root signature");
    }
    if (const auto bound = bindGraphicsPipelineHeaps(ctx, *pipeline); !bound) return bound;
    if (pipeline->rasterMotion && (!ctx->inRenderPass || !ctx->activeMotionTarget || !hasDepth)) {
        return mcdr::err("setPipeline", "raster motion pipeline requires its registered world pass");
    }
    if (ctx->activeMotionTarget || ctx->additionalColorTarget) {
        const UINT expected = static_cast<UINT>(ctx->activePassRtvs.size()) +
                              (pipeline->rasterMotion ? 1u : 0u) + (ctx->additionalColorTarget ? 1u : 0u);
        const bool depthOnly = !pipeline->rasterMotion && pipeline->colorTargetCount == 0;
        if (pipeline->colorTargetCount != UINT_MAX && pipeline->colorTargetCount != expected && !depthOnly) {
            return mcdr::err("setPipeline",
                             "pipeline color target count differs from the active world attachments");
        }
        const UINT targetCount = depthOnly ? 0u : expected;
        if (ctx->cachedPso == nullptr || ctx->rasterMotionSelected != pipeline->rasterMotion ||
            ctx->activePassBoundColorCount != targetCount) {
            std::array<D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> targets;
            if (targetCount > targets.size()) return mcdr::err("setPipeline", "too many color attachments");
            auto next = targets.begin();
            if (!depthOnly) next = std::ranges::copy(ctx->activePassRtvs, next).out;
            if (!depthOnly && ctx->additionalColorTarget) {
                if (const auto result = transitionAttachmentRanges(ctx, ctx->additionalColorTarget, false); !
                    result) return result;
                *next++ = ctx->additionalColorRtv;
            }
            if (pipeline->rasterMotion) {
                if (const auto result = transitionAttachmentRanges(ctx, ctx->activeMotionTarget, false); !
                    result) return result;
                *next = ctx->activeMotionRtv;
            }
            ctx->commandList->OMSetRenderTargets(targetCount, targetCount ? targets.data() : nullptr, FALSE,
                                                 ctx->activeDepthTarget ? &ctx->activePassDsv : nullptr);
            ctx->rasterMotionSelected = pipeline->rasterMotion;
            ctx->activePassBoundColorCount = targetCount;
        }
    }
    if (!pso) return mcdr::err("setPipeline", "graphics pipeline state is unavailable");
    const bool samePipeline = pipeline == ctx->currentPipeline;
    if (pso == ctx->cachedPso && samePipeline && !ctx->graphicsDrawState.dirty) {
        ctx->graphicsHasDepth = hasDepth;
        return {};
    }
    if (!samePipeline && retainRecordingReference(ctx->retainedGraphicsPipelines[ctx->currentListSlot], pipeline)) {
        pipeline->lifetimeReferences.fetch_add(1, std::memory_order_relaxed);
        frame_calls::record(FrameCall::PipelineRetains);
    }
    const bool rootChanged = ctx->graphicsBindingRoot != pipeline->rootSignature.Get();
    const bool layoutChanged = pipeline->ordinaryBindless && ctx->currentPipeline != pipeline &&
        (!ctx->currentPipeline ||
         ctx->currentPipeline->graphicsBindingTypes != pipeline->graphicsBindingTypes ||
         ctx->currentPipeline->graphicsBindingRegisters != pipeline->graphicsBindingRegisters);
    if (rootChanged || layoutChanged) {
        ctx->graphicsBindings.clear();
        ctx->graphicsBindingsValid = false;
        ctx->graphicsBindingTable = {};
        ctx->graphicsMaterialTable = 0;
        ctx->graphicsMaterialIndex = 0;
        ctx->graphicsMaterialValid = false;
        ctx->graphicsCbvCount = 0;
        ctx->graphicsDrawState.rootsDirty = true;
        invalidateGraphicsBindingReadCache(ctx);
    }
    if (rootChanged || ctx->graphicsDrawState.dirty) {
        ctx->commandList->SetGraphicsRootSignature(pipeline->rootSignature.Get());
        ctx->graphicsDrawState.rootsDirty = true;
    }
    if (rootChanged || !ctx->currentPipeline ||
        ctx->currentPipeline->pushConstantBytes != pipeline->pushConstantBytes)
        ctx->graphicsDrawState.pushConstantsValid = false;
    ctx->graphicsBindingRoot = pipeline->rootSignature.Get();
    if (pipeline->pushConstantBytes == 0) {
        ctx->graphicsDrawState.pushConstantBytes = 0;
        ctx->graphicsDrawState.pushRoot = pipeline->rootSignature.Get();
        ctx->graphicsDrawState.pushConstantsValid = true;
    }
    frame_calls::setPipelineState(ctx->commandList, pso);
    ctx->currentPipeline = pipeline;
    ctx->cachedPso = pso;
    ctx->graphicsHasDepth = hasDepth;
    D3D12_PRIMITIVE_TOPOLOGY topo = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    if (!pipeline->isMesh) {
        topo = toPrimitiveTopology(pipeline->topology);
        ctx->commandList->IASetPrimitiveTopology(topo);
    }
    DBG_LOG_DEBUG("setPipeline rootSig=%p pso=%p hasDepth=%d topoOrdinal=%d topo=%d",
                  (void*)pipeline->rootSignature.Get(), (void*)pso, (int)hasDepth, (int)pipeline->topology,
                  (int)topo);
    return {};
}

mcdr::Result<void> setScissor(CommandContext* ctx, int x, int y, int w, int h) {
    if (!ctx || !ctx->listOpen) {
        return mcdr::err("setScissor", "setScissor: no open command list");
    }
    D3D12_RECT rect{x, y, static_cast<LONG>(x) + w,
                    static_cast<LONG>(y) + h};
    const auto& previous = ctx->graphicsDrawState.scissor;
    if (!ctx->graphicsDrawState.dirty && ctx->graphicsDrawState.scissorValid &&
        rect.left == previous.left && rect.top == previous.top && rect.right == previous.right &&
        rect.bottom == previous.bottom)
        return {};
    ctx->commandList->RSSetScissorRects(1, &rect);
    ctx->graphicsDrawState.scissor = rect;
    ctx->graphicsDrawState.scissorValid = true;
    return {};
}

mcdr::Result<void> setViewport(CommandContext* ctx, int x, int y, int w, int h) {
    if (!ctx || !ctx->listOpen) {
        return mcdr::err("setViewport", "setViewport: no open command list");
    }
    if (w <= 0 || h <= 0) {
        return mcdr::err("setViewport", "setViewport: empty viewport");
    }
    D3D12_VIEWPORT vp{static_cast<FLOAT>(x),
                      static_cast<FLOAT>(y),
                      static_cast<FLOAT>(w),
                      static_cast<FLOAT>(h),
                      0.0f,
                      1.0f};
    const auto& previous = ctx->graphicsDrawState.viewport;
    if (!ctx->graphicsDrawState.dirty && ctx->graphicsDrawState.viewportValid &&
        vp.TopLeftX == previous.TopLeftX && vp.TopLeftY == previous.TopLeftY && vp.Width == previous.Width &&
        vp.Height == previous.Height && vp.MinDepth == previous.MinDepth && vp.MaxDepth == previous.MaxDepth)
        return {};
    ctx->commandList->RSSetViewports(1, &vp);
    ctx->graphicsDrawState.viewport = vp;
    ctx->graphicsDrawState.viewportValid = true;
    return {};
}

namespace {

bool validGraphicsInputBuffer(const Dx12Object* buffer) noexcept {
    return buffer && buffer->kind == Dx12Object::Kind::Buffer && buffer->resource &&
           buffer->heapType != D3D12_HEAP_TYPE_READBACK;
}

mcdr::Result<UINT> checkedVertexBufferBytes(const Dx12Object* buffer, long long offset, long long length) {
    if (!validGraphicsInputBuffer(buffer)) {
        return mcdr::err("setVertexBuffer", "setVertexBuffer: invalid buffer handle");
    }
    if (offset < 0 || offset >= buffer->size) {
        return mcdr::err("setVertexBuffer", "setVertexBuffer: offset out of bounds");
    }
    const auto bytes = length ? length : buffer->size - offset;
    if (bytes <= 0 || bytes > UINT_MAX || bytes > buffer->size - offset)
        return mcdr::err("setVertexBuffer", "Vertex range is out of bounds");
    return static_cast<UINT>(bytes);
}

bool recordVertexBufferView(CommandContext* ctx, UINT vertexSlot, Dx12Object* buffer,
                            const D3D12_VERTEX_BUFFER_VIEW& vb, bool sliced) {
    const auto& previous = ctx->graphicsVertexViews[vertexSlot];
    const bool sameBuffer = buffer == ctx->graphicsVertexBuffers[vertexSlot];
    ctx->graphicsVertexSlices[vertexSlot] = sliced;
    if (!ctx->graphicsDrawState.dirty && sameBuffer &&
        vb.BufferLocation == previous.BufferLocation && vb.SizeInBytes == previous.SizeInBytes &&
        vb.StrideInBytes == previous.StrideInBytes) return false;
    ctx->commandList->IASetVertexBuffers(vertexSlot, 1, &vb);
    ctx->graphicsVertexBuffers[vertexSlot] = buffer;
    ctx->graphicsVertexViews[vertexSlot] = vb;
    return true;
}

bool validIndexBuffer(const Dx12Object* buffer) noexcept {
    return validGraphicsInputBuffer(buffer) && buffer->size > 0 && buffer->size <= UINT_MAX;
}

bool recordIndexBufferView(CommandContext* ctx, Dx12Object* buffer, DXGI_FORMAT format) {
    const D3D12_INDEX_BUFFER_VIEW ib{buffer->bufferAddress, static_cast<UINT>(buffer->size), format};
    const auto& previous = ctx->graphicsIndexView;
    if (!ctx->graphicsDrawState.dirty && buffer == ctx->graphicsIndexBuffer &&
        ib.BufferLocation == previous.BufferLocation && ib.SizeInBytes == previous.SizeInBytes &&
        ib.Format == previous.Format)
        return false;
    ctx->commandList->IASetIndexBuffer(&ib);
    ctx->graphicsIndexBuffer = buffer;
    ctx->graphicsIndexView = ib;
    return true;
}

uint32_t graphicsBufferReadState(uint32_t current, uint32_t requested) {
    constexpr uint32_t reads = D3D12_RESOURCE_STATE_GENERIC_READ;
    return ((current | requested) & ~reads) == 0 ? current | requested : requested;
}

void transitionIaBuffer(CommandContext* context, Dx12Object* buffer, D3D12_RESOURCE_STATES state) {
    if (isUploadHeap(buffer->heapType)) return;
    const auto current = resourceSubresourceState(context, buffer->resource.Get(), 0, D3D12_RESOURCE_STATE_COMMON);
    const auto target = graphicsBufferReadState(current, state);
    if (current != target) transitionBufferTo(context, buffer, static_cast<D3D12_RESOURCE_STATES>(target));
}

}

mcdr::Result<void> setVertexBuffer(CommandContext* ctx, int slot, Dx12Object* buffer, long long offset,
                                   int stride, long long length) {
    if (!ctx || !ctx->listOpen) {
        return mcdr::err("setVertexBuffer", "setVertexBuffer: no open command list");
    }
    const auto vertexSlot = static_cast<UINT>(slot);
    if (vertexSlot >= kGraphicsVertexSlotCount) {
        return mcdr::err("setVertexBuffer", "setVertexBuffer: slot out of range");
    }
    const auto bytes = checkedVertexBufferBytes(buffer, offset, length);
    if (!bytes) return std::unexpected(bytes.error());
    if (stride < 0 || stride > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES)
        return mcdr::err("setVertexBuffer", "Vertex stride is out of range");
    const UINT declaredStride = ctx->currentPipeline ? ctx->currentPipeline->vertexStrides[vertexSlot] : 0;
    // A ranged view may contain extra attributes after the pipeline's declared vertex prefix.
    const UINT effectiveStride = length != 0 ? std::max(declaredStride, static_cast<UINT>(stride))
                                              : declaredStride ? declaredStride : static_cast<UINT>(stride);
    transitionIaBuffer(ctx, buffer, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
    if (buffer != ctx->graphicsVertexBuffers[vertexSlot]) retainObjectForRecording(ctx, buffer);
    if (recordVertexBufferView(ctx, vertexSlot, buffer,
            {buffer->bufferAddress + static_cast<UINT64>(offset), *bytes, effectiveStride}, length != 0)) {
        DBG_LOG_DEBUG("setVertexBuffer: slot=%d buf=%p size=%lld off=%lld javaStride=%d effStride=%d heap=%d",
                      slot, (void*)buffer, (long long)buffer->size, (long long)offset, (int)stride,
                      (int)effectiveStride, (int)buffer->heapType);
    }
    return {};
}

mcdr::Result<void> setIndexBuffer(CommandContext* ctx, Dx12Object* buffer, int indexType) {
    if (!ctx || !ctx->listOpen) {
        return mcdr::err("setIndexBuffer", "setIndexBuffer: no open command list");
    }
    if (!validIndexBuffer(buffer) || (indexType != 0 && indexType != 1)) {
        return mcdr::err("setIndexBuffer", "setIndexBuffer: invalid buffer handle");
    }
    transitionIaBuffer(ctx, buffer, D3D12_RESOURCE_STATE_INDEX_BUFFER);
    if (buffer != ctx->graphicsIndexBuffer) retainObjectForRecording(ctx, buffer);
    if (recordIndexBufferView(ctx, buffer, indexType == 1 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT)) {
        DBG_LOG_DEBUG("setIndexBuffer: buf=%p size=%lld idxWidth=%d heap=%d", (void*)buffer,
                      (long long)buffer->size, indexType == 1 ? 4 : 2, (int)buffer->heapType);
    }
    return {};
}

namespace {

mcdr::Result<D3D12_SHADER_RESOURCE_VIEW_DESC> bufferSrvDescription(
    const Dx12Object* buffer, long long offset, long long length, int texelFormat) {
    if (offset < 0 || length <= 0 || offset > buffer->size || length > buffer->size - offset) {
        return mcdr::err("bufferSrvDescription", "Buffer SRV range is invalid");
    }
    const bool raw = texelFormat == -1;
    D3D12_SHADER_RESOURCE_VIEW_DESC description{};
    description.Format = raw ? DXGI_FORMAT_R32_TYPELESS : toDxgiFormat(texelFormat);
    if (description.Format == DXGI_FORMAT_UNKNOWN) {
        return mcdr::err("bufferSrvDescription", "Buffer SRV format is unsupported");
    }
    const UINT elementBytes = raw ? 4u : std::max<UINT>(1u, blockSizeFor(description.Format));
    if (offset % elementBytes != 0 || (!raw && length % elementBytes != 0)) {
        return mcdr::err("bufferSrvDescription", "Buffer SRV offset or length is unaligned");
    }
    const UINT64 elementCount = (static_cast<UINT64>(length) + elementBytes - 1) / elementBytes;
    if (elementCount > UINT_MAX || static_cast<UINT64>(offset) + elementCount * elementBytes
        > buffer->resource->GetDesc().Width) {
        return mcdr::err("bufferSrvDescription", "Buffer SRV exceeds its allocation");
    }
    description.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    description.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    description.Buffer.FirstElement = static_cast<UINT64>(offset) / elementBytes;
    description.Buffer.NumElements = static_cast<UINT>(elementCount);
    description.Buffer.Flags = raw ? D3D12_BUFFER_SRV_FLAG_RAW : D3D12_BUFFER_SRV_FLAG_NONE;
    return description;
}

}

namespace {

ID3D12DescriptorHeap* drawHeapFor(CommandContext* ctx) {
    return ctx->resourceDrawHeap ? ctx->resourceDrawHeap.Get() : gCtx.drawHeap.Get();
}

UINT drawHeapSlotFor(CommandContext* ctx, UINT offset) {
    return ctx->resourceDrawHeap ? offset : ctx->drawHeapSlotBase + offset;
}

UINT drawHeapCapacityFor(CommandContext* ctx) {
    return ctx->resourceDrawHeap ? ctx->resourceDrawCapacity : syncRingCapacity();
}

bool growDrawHeap(CommandContext* ctx, UINT required) {
    if (!ctx || required == 0) return false;
    if (required > UINT_MAX - ctx->nextDrawSlot) return false;
    const UINT needed = ctx->nextDrawSlot + required;
    const UINT current = ctx->resourceDrawHeap ? ctx->resourceDrawCapacity : 0;
    if (ctx->resourceDrawHeap && needed <= current) return true;
    if (ctx->resourceDrawHeap && ctx->nextDrawSlot != 0 && ctx->currentPipeline && ctx->currentPipeline->
        isMesh &&
        !ctx->currentPipeline->meshVisibleWork)
        return false;
    const UINT doubled = current > 0 && current <= UINT_MAX / 2 ? current * 2 : 0;
    const UINT capacity = std::max(needed, std::max(256u, doubled));
    D3D12_DESCRIPTOR_HEAP_DESC desc{};
    desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    desc.NumDescriptors = capacity;
    desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ComPtr<ID3D12DescriptorHeap> page;
    if (FAILED(gCtx.device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(page.GetAddressOf())))) return false;
    if (ctx->resourceDrawHeap)
        ctx->recordingLeases[ctx->currentListSlot].push_back(
            std::make_shared<ComPtr<ID3D12DescriptorHeap>>(ctx->resourceDrawHeap));
    ctx->descriptorHeaps[ctx->currentListSlot].draw = page;
    ctx->resourceDrawHeap = page;
    ctx->resourceDrawCapacity = capacity;
    ctx->nextDrawSlot = 0;
    ++ctx->drawHeapEpoch;
    ctx->graphicsDrawState.rootsDirty = true;
    bindDrawDescriptorHeap(ctx);
    return true;
}

}

mcdr::Result<DrawDescriptorRange> allocateDrawDescriptors(CommandContext* context, UINT count) {
    if (!context || !context->listOpen || !context->commandList || count == 0) {
        return mcdr::err("allocateDrawDescriptors",
                         "Draw descriptor allocation requires an open recording and a nonempty range");
    }
    if (!growDrawHeap(context, count)) {
        return mcdr::err("allocateDrawDescriptors", "Draw descriptor heap growth failed");
    }
    const UINT offset = context->nextDrawSlot;
    const SIZE_T byteOffset = static_cast<SIZE_T>(drawHeapSlotFor(context, offset)) * gCtx.drawInc;
    DrawDescriptorRange range{drawHeapFor(context)->GetCPUDescriptorHandleForHeapStart(),
                              drawHeapFor(context)->GetGPUDescriptorHandleForHeapStart(), offset};
    range.cpu.ptr += byteOffset;
    range.gpu.ptr += byteOffset;
    context->nextDrawSlot += count;
    frame_calls::record(FrameCall::TransientDescriptorSlots, count);
    return range;
}

namespace {

std::mutex textureMipPipelineMutex;

mcdr::Result<TextureMipPipeline> textureMipPipeline(DXGI_FORMAT format) {
    const std::scoped_lock lock(textureMipPipelineMutex);
    if (auto cached = gCtx.textureMipPipelines.find(format); cached != gCtx.textureMipPipelines.end()) {
        return cached->second;
    }

    constexpr unsigned required = D3D12_FORMAT_SUPPORT1_RENDER_TARGET | D3D12_FORMAT_SUPPORT1_SHADER_LOAD |
                                  D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{format, {}, {}};
    if (FAILED(gCtx.device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
        (support.Support1 & required) != required) {
        return mcdr::err("textureMips", "Color format cannot generate mips: " + std::to_string(format));
    }
    const auto profile = graphicsShaderModelProfile();
    if (profile.empty()) return mcdr::err("textureMips", sm69RequirementText());
    std::vector<uint8_t> vertex, pixel;
    if (const auto result = compileHlslResource(L"GENERATE_TEXTURE_MIPS", "vertexMain", "vs_" + profile, vertex);
        !result) return std::unexpected(result.error());
    if (const auto result = compileHlslResource(L"GENERATE_TEXTURE_MIPS", "pixelMain", "ps_" + profile, pixel);
        !result) return std::unexpected(result.error());

    const D3D12_DESCRIPTOR_RANGE source{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER table{};
    table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    table.DescriptorTable = {1, &source};
    table.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxAnisotropy = 1;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    const D3D12_ROOT_SIGNATURE_DESC rootDesc{1, &table, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> signature, errors;
    if (const HRESULT result = D3D12SerializeRootSignature(
            &rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, &errors); FAILED(result)) {
        return mcdr::err("textureMips", errors ? static_cast<const char*>(errors->GetBufferPointer())
                                                : formatBackendResult(result));
    }
    TextureMipPipeline pipeline;
    if (const HRESULT result = gCtx.device->CreateRootSignature(
            0, signature->GetBufferPointer(), signature->GetBufferSize(), IID_PPV_ARGS(&pipeline.root));
        FAILED(result)) {
        return mcdr::err("textureMips", "Root signature failed: " + formatBackendResult(result));
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC description{};
    description.pRootSignature = pipeline.root.Get();
    description.VS = {vertex.data(), vertex.size()};
    description.PS = {pixel.data(), pixel.size()};
    description.BlendState.RenderTarget[0] = {
        FALSE, FALSE, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD,
        D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD,
        D3D12_LOGIC_OP_NOOP, D3D12_COLOR_WRITE_ENABLE_ALL};
    description.SampleMask = UINT_MAX;
    description.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    description.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    description.RasterizerState.DepthClipEnable = TRUE;
    description.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    description.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    description.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    description.NumRenderTargets = 1;
    description.RTVFormats[0] = format;
    description.SampleDesc.Count = 1;
    recordPipelineCreation();
    if (const HRESULT result = gCtx.device->CreateGraphicsPipelineState(&description, IID_PPV_ARGS(&pipeline.pso));
        FAILED(result)) {
        return mcdr::err("textureMips", "Pipeline creation failed: " + formatBackendResult(result));
    }
    return gCtx.textureMipPipelines.emplace(format, std::move(pipeline)).first->second;
}

}

mcdr::Result<void> generateTextureMips(CommandContext* context, Dx12Object* texture) {
    if (!context || !context->listOpen || !context->commandList || context->inRenderPass) {
        return mcdr::err("textureMips", "An open recording outside a render pass is required");
    }
    if (!texture || texture->kind != Dx12Object::Kind::Texture || !texture->resource) {
        return mcdr::err("textureMips", "Invalid texture");
    }
    const auto& layout = texture->textureLayout;
    if (!layout.singleSample2D || layout.layers != 1 || layout.planes != 1 ||
        !(layout.flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) ||
        (layout.flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) {
        return mcdr::err("textureMips", "A sampleable color texture with one layer is required");
    }
    if (layout.mips <= 1) return {};
    const auto pipeline = textureMipPipeline(texture->dxgiFormat);
    if (!pipeline) return std::unexpected(pipeline.error());
    std::array<D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_REQ_MIP_LEVELS> targets;
    for (UINT level = 1; level < layout.mips; ++level) {
        const auto target = frameRtvFor(context, texture, static_cast<int>(level));
        if (!target) return std::unexpected(target.error());
        targets[level] = *target;
    }

    auto descriptors = allocateDrawDescriptors(context, layout.mips - 1u);
    if (!descriptors) return std::unexpected(descriptors.error());
    restoreDrawHeap(context);
    retainObjectForRecording(context, texture);
    const auto description = texture->resource->GetDesc();
    auto* list = context->commandList;
    list->SetGraphicsRootSignature(pipeline->root.Get());
    frame_calls::setPipelineState(list, pipeline->pso.Get());
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    ComPtr<ID3D12GraphicsCommandList5> shadingRate;
    if (gCtx.caps.shadingRateSupported() &&
        (context->recordedShadingRate != D3D12_SHADING_RATE_1X1 ||
         context->recordedShadingCombiners[0] != D3D12_SHADING_RATE_COMBINER_PASSTHROUGH ||
         context->recordedShadingCombiners[1] != D3D12_SHADING_RATE_COMBINER_PASSTHROUGH) &&
        SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&shadingRate)))) {
        constexpr D3D12_SHADING_RATE_COMBINER passthrough[] = {
            D3D12_SHADING_RATE_COMBINER_PASSTHROUGH, D3D12_SHADING_RATE_COMBINER_PASSTHROUGH};
        shadingRate->RSSetShadingRate(D3D12_SHADING_RATE_1X1, passthrough);
    }

    mcdr::Result<void> result;
    for (UINT level = 1; level < layout.mips; ++level) {
        const UINT sourceLevel = level - 1;
        {
            TransitionBatch barriers(*context);
            result = barriers.transition({texture->resource.Get(), sourceLevel, 1, layout.subresources,
                                          D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE});
            if (!result) break;
            result = barriers.transition({texture->resource.Get(), level, 1, layout.subresources,
                                          D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET});
            if (!result) break;
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC source{};
        source.Format = texture->dxgiFormat;
        source.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        source.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        source.Texture2D.MostDetailedMip = sourceLevel;
        source.Texture2D.MipLevels = 1;
        frame_calls::createShaderResourceView(gCtx.device, texture->resource.Get(), &source, descriptors->cpu);
        frame_calls::setGraphicsRootDescriptorTable(list, 0, descriptors->gpu);
        descriptors->cpu.ptr += gCtx.drawInc;
        descriptors->gpu.ptr += gCtx.drawInc;
        const auto mipWidth = std::max(1u, static_cast<UINT>(description.Width) >> level);
        const auto mipHeight = std::max(1u, description.Height >> level);
        const D3D12_VIEWPORT viewport{0, 0, static_cast<float>(mipWidth), static_cast<float>(mipHeight), 0, 1};
        const D3D12_RECT scissor{0, 0, static_cast<LONG>(mipWidth), static_cast<LONG>(mipHeight)};
        list->OMSetRenderTargets(1, &targets[level], FALSE, nullptr);
        list->RSSetViewports(1, &viewport);
        list->RSSetScissorRects(1, &scissor);
        frame_calls::record(FrameCall::Draws);
        list->DrawInstanced(3, 1, 0, 0);
    }

    list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
    if (shadingRate) shadingRate->RSSetShadingRate(context->recordedShadingRate, context->recordedShadingCombiners);
    transitionTextureTo(context, texture, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    return result;
}

namespace {

mcdr::Result<void> mergeGraphicsReads(CommandContext* context,
                                      std::vector<GraphicsResourceRange>& destination,
                                      const std::vector<GraphicsResourceRange>& source) {
    for (const auto& range : source) {
        for (const auto& attachment : context->activeAttachmentRanges) {
            if (range.object->resource.Get() == attachment.object->resource.Get() &&
                static_cast<uint64_t>(range.firstSubresource) < static_cast<uint64_t>(attachment.
                    firstSubresource) + attachment.subresourceCount &&
                static_cast<uint64_t>(attachment.firstSubresource) < static_cast<uint64_t>(range.
                    firstSubresource) + range.subresourceCount) {
                return mcdr::err("graphicsInputs",
                                 "graphics input overlaps an active color, depth or motion attachment");
            }
        }
    }
    for (const auto& range : source) {
        const auto resource = range.object->resource.Get();
        if (range.state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
            if (std::ranges::any_of(destination, [resource](const auto& entry) {
                return entry.object->resource.Get() == resource;
            })) return mcdr::err("graphicsInputs", "Storage resource overlaps another binding");
            destination.push_back(range);
            continue;
        }
        if (range.object->kind == Dx12Object::Kind::Buffer) {
            const auto found = std::ranges::find_if(destination, [&](const auto& existing) {
                return existing.object->resource.Get() == resource;
            });
            if (found == destination.end()) destination.push_back(range);
            else if (found->state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
                return mcdr::err("graphicsInputs", "Storage buffer overlaps another binding");
            else found->state |= range.state;
            continue;
        }
        // Texture bindings all use the combined pixel and non-pixel SRV state.
        // Keep a complete view contiguous, including overlaps between two views.
        auto first = range.firstSubresource;
        auto end = first + range.subresourceCount;
        for (auto it = destination.begin(); it != destination.end();) {
            const auto existingEnd = it->firstSubresource + it->subresourceCount;
            if (it->object->resource.Get() != resource || existingEnd < first || end < it->firstSubresource) {
                ++it;
                continue;
            }
            if (it->state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
                return mcdr::err("graphicsInputs", "Storage texture overlaps an SRV");
            if (it->firstSubresource <= first && existingEnd >= end) break;
            first = std::min(first, it->firstSubresource);
            end = std::max(end, existingEnd);
            it = destination.erase(it);
        }
        if (std::ranges::none_of(destination, [&](const auto& existing) {
            return existing.object->resource.Get() == resource && existing.firstSubresource <= first &&
                   existing.firstSubresource + existing.subresourceCount >= end;
        }))
            destination.push_back({range.object, first, end - first, range.state});
    }
    return {};
}

mcdr::Result<void> addBufferRead(std::vector<GraphicsResourceRange>& ranges,
                                 Dx12Object* object, uint32_t state) {
    if (!object || object->kind != Dx12Object::Kind::Buffer || !object->resource) {
        return mcdr::err("graphicsInputs", "graphics input buffer is invalid");
    }
    if (object->heapType == D3D12_HEAP_TYPE_READBACK) {
        return mcdr::err("graphicsInputs", "READBACK buffers cannot be graphics inputs");
    }
    ranges.push_back({object, 0, 1, isUploadHeap(object->heapType)
                                        ? static_cast<uint32_t>(D3D12_RESOURCE_STATE_GENERIC_READ)
                                        : state});
    return {};
}

static bool validConstantRange(const mcdr_binding_slot& binding) noexcept {
    return binding.offset >= 0 && binding.offset < binding.buffer->size && binding.length >= 0 &&
           binding.length <= binding.buffer->size - binding.offset &&
           (binding.buffer->bufferAddress + static_cast<UINT64>(binding.offset)) % 256 == 0;
}

mcdr::Result<void> validateRegisteredTexture(const mcdr_binding_slot& binding) {
    if (!binding.view->gpuHandle.ptr)
        return mcdr::err("graphicsInputs", "Texture has no persistent descriptor");
    if (binding.sampler &&
        (binding.sampler->kind != Dx12Object::Kind::Sampler || !binding.sampler->gpuHandle.ptr))
        return mcdr::err("graphicsInputs", "Invalid texture sampler");
    return {};
}

mcdr::Result<void> bindingRanges(CommandContext* context, const mcdr_binding_slot* bindings,
                                 uint32_t count, std::vector<GraphicsResourceRange>& ranges,
                                 const Dx12Pipeline* pipeline) {
    if (pipeline && pipeline->graphicsBindingLayoutKnown) {
        if (count != pipeline->graphicsBindingTypes.size()) {
            return mcdr::err("graphicsInputs",
                             "graphics binding packet does not match the current root layout");
        }
        for (uint32_t index = 0; index < count; ++index) {
            if (bindings[index].type != pipeline->graphicsBindingTypes[index]) {
                return mcdr::err("graphicsInputs",
                                 "graphics binding type differs from the current root layout");
            }
        }
    }
    auto& pending = context->graphicsBindingPendingScratch;
    pending.clear();
    for (uint32_t index = 0; index < count; ++index) {
        const auto& binding = bindings[index];
        if (binding.type == MCDR_BINDING_TERRAIN_CONSTANTS_V1) {
            if (!pipeline || !pipeline->terrainIndexedSignature || binding.buffer || binding.view || binding.sampler ||
                binding.offset != 0 || binding.length != 0 || binding.texelFormat != 0)
                return mcdr::err("bindingRanges", "Terrain constants require an empty terrain binding");
            continue;
        }
        if (binding.type >= 3 && (!pipeline || (!pipeline->registeredGraphics && !pipeline->computeState)))
            return mcdr::err("bindingRanges", "Storage requires a declared DXIL pipeline");
        if (binding.type == 3) {
            auto* texture = binding.view;
            if (!texture || texture->kind != Dx12Object::Kind::Texture || !texture->resource ||
                !(texture->usage & 32) || !texture->gpuHandle.ptr)
                return mcdr::err("bindingRanges", "Invalid storage texture");
            pending.push_back({texture, 0, 1, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 4});
            continue;
        }
        if (binding.type == 4 || binding.type == 5) {
            auto* buffer = binding.buffer;
            if (!buffer || buffer->kind != Dx12Object::Kind::Buffer || !buffer->resource ||
                !(buffer->usage & kBufferUavUsage) || !buffer->bufferAddress || binding.offset != 0 ||
                binding.length != buffer->size || binding.length % 4 != 0)
                return mcdr::err("bindingRanges", "Invalid storage buffer or byte range");
            if (binding.type == 4) pending.push_back({buffer, 0, 1, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 4});
            else pending.push_back({buffer, 0, 1, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE});
            continue;
        }
        if (binding.type == 0 || binding.type == 2) {
            const auto state = binding.type == 0
                                   ? D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER
                                   : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                     D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            if (const auto result = addBufferRead(pending, binding.buffer, state); !result) return result;
            if (binding.type == 0) {
                if (!validConstantRange(binding)) {
                    return mcdr::err("graphicsInputs", "graphics CBV offset, length or alignment is invalid");
                }
            } else if (const auto description = bufferSrvDescription(binding.buffer, binding.offset,
                                                                     binding.length,
                                                                     binding.texelFormat); !description)
                return std::unexpected(description.error());
        } else if (binding.type == 1) {
            const auto* view = binding.view;
            if (!view || view->kind != Dx12Object::Kind::TextureView || !view->hasSrvDesc ||
                !view->cpuHandle.ptr || !view->sourceTexture) {
                return mcdr::err("graphicsInputs", "graphics texture view has no valid SRV metadata");
            }
            if (pipeline && pipeline->registeredGraphics) {
                if (const auto checked = validateRegisteredTexture(binding); !checked) return checked;
            }
            const auto& description = view->srvDesc;
            mcdr::Result<void> result;
            constexpr uint32_t state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                       D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            if (description.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) {
                result = textureSubresourceRanges(pending, view->sourceTexture,
                                                  description.Texture2D.MostDetailedMip,
                                                  description.Texture2D.MipLevels,
                                                  0, 1, description.Texture2D.PlaneSlice, TexturePlanes::Single, state);
            } else if (description.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE3D) {
                result = textureSubresourceRanges(pending, view->sourceTexture,
                                                  description.Texture3D.MostDetailedMip,
                                                  description.Texture3D.MipLevels,
                                                  0, 1, 0, TexturePlanes::Single, state);
            } else if (description.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBE) {
                result = textureSubresourceRanges(pending, view->sourceTexture,
                                                  description.TextureCube.MostDetailedMip,
                                                  description.TextureCube.MipLevels,
                                                  0, 6, 0, TexturePlanes::Single, state);
            } else return mcdr::err("graphicsInputs", "graphics SRV dimension is unsupported");
            if (!result) return result;
        } else return mcdr::err("graphicsInputs", "unknown graphics binding type");
    }
    return mergeGraphicsReads(context, ranges, pending);
}

mcdr::Result<void> applyGraphicsRanges(CommandContext* context,
                                       const std::vector<GraphicsResourceRange>& ranges) {
    TransitionBatch batch(*context);
    for (const auto& range : ranges) {
        if (!range.owner) retainObjectForRecording(context, range.object);
        if (isUploadHeap(range.object->heapType)) continue;
        auto* resource = range.object->resource.Get();
        auto target = range.state;
        if (range.subresourceCount == 1) {
            const auto current = resourceSubresourceState(context, resource, range.firstSubresource,
                                                          D3D12_RESOURCE_STATE_COMMON);
            if (range.object->kind == Dx12Object::Kind::Buffer)
                target = graphicsBufferReadState(current, target);
            if (current == target) continue;
        } else if (!context->subresourceState.contains(resource)) {
            const auto uniform = context->resourceState.find(resource);
            const auto state = uniform == context->resourceState.end()
                ? D3D12_RESOURCE_STATE_COMMON : uniform->second;
            if (static_cast<uint32_t>(state) == range.state) continue;
        }
        const auto total = range.object->kind == Dx12Object::Kind::Buffer ? 1u : range.object->textureLayout.subresources;
        if (auto result = batch.transition({resource, range.firstSubresource,
                range.subresourceCount, total, D3D12_RESOURCE_STATE_COMMON, target}); !result) return result;
    }
    return {};
}

}

void invalidateGraphicsInputBindings(void* rawContext, bool invalidateIa) {
    auto* context = static_cast<CommandContext*>(rawContext);
    if (!context) return;
    invalidateGraphicsBindingReadCache(context);
    context->cachedPso = nullptr;
    context->graphicsDrawState.dirty = true;
    context->graphicsDrawState.rootsDirty = true;
    if (invalidateIa) {
        context->graphicsBindings.clear();
        context->graphicsCbvCount = 0;
        context->graphicsBindingsValid = false;
        context->graphicsBindingRoot = nullptr;
        context->graphicsBindingTable = {};
        context->graphicsBindingTableEpoch = 0;
        context->graphicsMaterialTable = 0;
        context->graphicsMaterialIndex = 0;
        context->graphicsMaterialValid = false;
        context->graphicsDrawState = {};
        for (auto& buffer : context->graphicsVertexBuffers) buffer = nullptr;
        context->graphicsIndexBuffer = nullptr;
        for (auto& view : context->graphicsVertexViews) view = {};
        context->graphicsVertexSlices.fill(false);
        context->graphicsIndexView = {};
    }
}

void restoreGraphicsInputAssembly(void* rawContext) {
    auto* context = static_cast<CommandContext*>(rawContext);
    if (!context || !context->listOpen || !context->commandList) return;
    for (UINT slot = 0; slot < kGraphicsVertexSlotCount; ++slot) {
        if (context->graphicsVertexBuffers[slot]) {
            context->commandList->IASetVertexBuffers(slot, 1, &context->graphicsVertexViews[slot]);
        }
    }
    if (context->graphicsIndexBuffer) context->commandList->IASetIndexBuffer(&context->graphicsIndexView);
}

mcdr::Result<void> collectGraphicsInputs(void* rawContext, bool indexed, void* indirectCommands) {
    auto* context = static_cast<CommandContext*>(rawContext);
    if (!context || !context->listOpen || !context->commandList || !context->currentPipeline) {
        return mcdr::err("graphicsInputs",
                         "graphics input collection requires an active pipeline and recording");
    }
    if (const auto ready = ensureGraphicsState(context); !ready) return std::unexpected(ready.error());
    context->graphicsInputRanges.clear();
    const auto* pipeline = context->currentPipeline;
    if (!pipeline->graphicsBindingLayoutKnown) {
        return mcdr::err("graphicsInputs", "graphics pipeline has no declared binding layout");
    }
    if (pipeline->isMesh && indexed) {
        return mcdr::err("graphicsInputs", "mesh pipelines cannot consume IA index input");
    }
    if (!pipeline->graphicsBindingTypes.empty() && (!context->graphicsBindingsValid ||
                                                    context->graphicsBindingRoot != pipeline->rootSignature.
                                                    Get())) {
        return mcdr::err("graphicsInputs", "effective graphics bindings were invalidated");
    }
    auto& pending = context->graphicsCollectScratch;
    const bool bindingLayoutMatches = context->graphicsBindings.size() == pipeline->graphicsBindingTypes.
                                      size() &&
                                      std::equal(context->graphicsBindings.begin(),
                                                 context->graphicsBindings.end(),
                                                 pipeline->graphicsBindingTypes.begin(),
                                                 [](const auto& binding, const auto type) {
                                                     return binding.type == type;
                                                 });
    const bool reuseBindingReads = context->graphicsBindingReadCacheValid &&
                                   context->graphicsBindingsValid && context->graphicsBindingRoot == pipeline
                                   ->rootSignature.Get() &&
                                   bindingLayoutMatches;
    if (reuseBindingReads) {
        context->graphicsInputRanges = context->graphicsBindingReadCache;
        pending.clear();
    } else {
        pending.clear();
        if (const auto result = bindingRanges(context, context->graphicsBindings.data(),
                                                  static_cast<uint32_t>(context->graphicsBindings.size()),
                                                  pending, pipeline); !result)
            return result;
    }
    if (!pipeline->isMesh) {
        for (UINT slot = 0; slot < pipeline->vertexStrides.size(); ++slot) {
            if (pipeline->vertexStrides[slot] == 0) continue;
            auto* vertexBuffer = context->graphicsVertexBuffers[slot];
            if (!vertexBuffer) {
                return mcdr::err("graphicsInputs", "effective graphics vertex input is missing");
            }
            if (const auto result = addBufferRead(pending, vertexBuffer,
                                                  D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER); !result)
                return result;
        }
        if (indexed) {
            auto* indexBuffer = context->graphicsIndexBuffer;
            if (const auto result = addBufferRead(pending, indexBuffer,
                                                  D3D12_RESOURCE_STATE_INDEX_BUFFER); !result)
                return result;
        }
    }
    if (indirectCommands) {
        if (const auto result = addBufferRead(pending, static_cast<Dx12Object*>(indirectCommands),
                                              D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT); !result)
            return result;
    }
    if (reuseBindingReads) {
        if (!pending.empty()) {
            if (const auto result = mergeGraphicsReads(context, context->graphicsInputRanges, pending); !
                result)
                return result;
        }
    } else {
        if (const auto result = mergeGraphicsReads(context, context->graphicsInputRanges, pending); !result)
            return result;
    }
    return {};
}

mcdr::Result<void> appendGraphicsInputBindings(void* rawContext, const void* rawBindings, uint32_t count) {
    auto* context = static_cast<CommandContext*>(rawContext);
    if (!context || !context->listOpen || !context->commandList || (count != 0 && !rawBindings)) {
        return mcdr::err("graphicsInputs", "additional graphics binding input is invalid");
    }
    return bindingRanges(context, static_cast<const mcdr_binding_slot*>(rawBindings), count,
                         context->graphicsInputRanges, nullptr);
}

mcdr::Result<void> applyGraphicsInputReads(void* rawContext) {
    auto* context = static_cast<CommandContext*>(rawContext);
    if (!context || !context->listOpen || !context->commandList) {
        return mcdr::err("graphicsInputs", "graphics input reads require an open recording");
    }
    if (const auto result = applyGraphicsRanges(context, context->graphicsInputRanges); !result) return
        result;
    return {};
}

namespace {

bool sameBinding(const mcdr_binding_slot& left, const mcdr_binding_slot& right) {
    if (left.type != right.type) return false;
    if (left.type == 1) return left.view == right.view && left.sampler == right.sampler;
    if (left.type == 3) return left.view == right.view;
    if (left.type == MCDR_BINDING_TERRAIN_CONSTANTS_V1 &&
        (left.view != right.view || left.sampler != right.sampler)) return false;
    return left.buffer == right.buffer && left.offset == right.offset && left.length == right.length &&
           (left.type == 0 || left.texelFormat == right.texelFormat);
}

UINT registeredBindingParameterCount(int32_t type) noexcept {
    return type == 1 ? 2u : 1u;
}

mcdr::Result<DrawDescriptorRange> allocateSharedGraphicsDescriptors(CommandContext* context, UINT count) {
    if (context->terrainDrawContext == UINT_MAX) {
        const std::scoped_lock lock(gRecordingContextsMutex);
        const auto available = std::ranges::find(gTerrainDrawContexts, false);
        if (available == gTerrainDrawContexts.end())
            return mcdr::err("pushDescriptors", "Shared descriptor context slots exhausted");
        *available = true;
        context->terrainDrawContext = static_cast<UINT>(available - gTerrainDrawContexts.begin());
    }
    constexpr UINT capacity = TerrainDescriptorPool::tableDescriptorsPerSlot;
    if (count > capacity - context->nextTerrainDrawSlot)
        return mcdr::err("pushDescriptors", "Shared draw descriptor slot exhausted");
    const UINT offset = kTerrainDrawTableBase +
        (context->terrainDrawContext * 3u + context->currentListSlot) * capacity + context->nextTerrainDrawSlot;
    context->nextTerrainDrawSlot += count;
    DrawDescriptorRange range{gCtx.srvHeap->GetCPUDescriptorHandleForHeapStart(),
                              gCtx.srvHeap->GetGPUDescriptorHandleForHeapStart(), offset};
    const SIZE_T bytes = static_cast<SIZE_T>(offset) * gCtx.srvInc;
    range.cpu.ptr += bytes;
    range.gpu.ptr += bytes;
    return range;
}

mcdr::Result<UINT> persistentBufferSrv(const mcdr_binding_slot& binding) {
    auto* buffer = binding.buffer;
    const std::scoped_lock lock(gBufferSrvMutex);
    const auto existing = std::ranges::find_if(buffer->bufferSrvs, [&](const auto& descriptor) {
        return descriptor.offset == binding.offset && descriptor.length == binding.length &&
               descriptor.format == binding.texelFormat;
    });
    if (existing != buffer->bufferSrvs.end()) return existing->index;
    const auto description = bufferSrvDescription(buffer, binding.offset, binding.length, binding.texelFormat);
    if (!description) return std::unexpected(description.error());
    const int slot = popFreeSrvSlot();
    if (slot < 0) return mcdr::err("pushDescriptors", "Persistent SRV heap is exhausted");
    auto cpu = gCtx.srvHeap->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(slot) * gCtx.srvInc;
    frame_calls::createShaderResourceView(gCtx.device, buffer->resource.Get(), &*description, cpu);
    const auto index = static_cast<UINT>(slot);
    buffer->bufferSrvs.push_back({binding.offset, binding.length, binding.texelFormat, index});
    return index;
}

mcdr::Result<D3D12_GPU_DESCRIPTOR_HANDLE> writeOrdinaryExtraCbvs(
    CommandContext* context, std::span<const mcdr_binding_slot> bindings, UINT count) {
    auto& pages = context->graphicsCbvPages[context->currentListSlot];
    const UINT needed = count - kOrdinaryRootCbvs;
    if (needed > kOrdinaryCbvsPerPage - context->nextGraphicsCbvOffset) {
        const std::scoped_lock lock(gFreeSlotMutex);
        const auto page = std::ranges::find(gOrdinaryCbvPages, false);
        if (page == gOrdinaryCbvPages.end())
            return mcdr::err("pushDescriptors", "Ordinary graphics CBV descriptor pages exhausted");
        *page = true;
        pages.push_back(static_cast<UINT>(page - gOrdinaryCbvPages.begin()));
        context->nextGraphicsCbvOffset = 0;
    }
    const UINT slot = kOrdinaryCbvTableBase + pages.back() * kOrdinaryCbvsPerPage +
                      context->nextGraphicsCbvOffset;
    context->nextGraphicsCbvOffset += needed;
    frame_calls::record(FrameCall::TransientDescriptorSlots, needed);
    const auto bytes = static_cast<SIZE_T>(slot) * gCtx.srvInc;
    auto cpu = gCtx.srvHeap->GetCPUDescriptorHandleForHeapStart();
    auto gpu = gCtx.srvHeap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += bytes;
    gpu.ptr += bytes;
    UINT cbv = 0;
    for (const auto& binding : bindings) {
        if (binding.type != 0 || cbv++ < kOrdinaryRootCbvs) continue;
        const auto remaining = binding.buffer->size - binding.offset;
        const auto size = std::min<UINT64>(static_cast<UINT64>(binding.length != 0 ? binding.length : remaining),
                                           D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16u);
        constexpr auto alignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
        const D3D12_CONSTANT_BUFFER_VIEW_DESC description{
            binding.buffer->bufferAddress + static_cast<UINT64>(binding.offset),
            static_cast<UINT>((size + alignment - 1) & ~(UINT64{alignment} - 1))};
        frame_calls::createConstantBufferView(gCtx.device, &description, cpu);
        cpu.ptr += gCtx.srvInc;
    }
    return gpu;
}

mcdr::Result<D3D12_GPU_DESCRIPTOR_HANDLE> drawSrvTable(CommandContext* context,
                                                       std::span<const mcdr_binding_slot> bindings,
                                                       UINT count, DescriptorBindPoint point) {
    if (count == 0) return D3D12_GPU_DESCRIPTOR_HANDLE{};
    DrawSrvTable* entry = nullptr;
    size_t hash = count;
    std::array<DrawSrvKey, DrawSrvTable::maxViews> keys;
    const auto mix = [&](size_t value) {
        hash ^= value + size_t{0x9e3779b97f4a7c15} + (hash << 6) + (hash >> 2);
    };
    const uint64_t heapEpoch = context->drawHeapEpoch;
    const bool terrain = point != DescriptorBindPoint::Compute && context->currentPipeline &&
                         context->currentPipeline->terrainLayerSignature;
    mix(terrain ? 1u : 0u);
    if (point == DescriptorBindPoint::Graphics && count <= keys.size()) {
        size_t index = 0;
        for (const auto& binding : bindings) {
            if (binding.type == 0) continue;
            const bool texture = binding.type == 1;
            auto* object = texture ? binding.view : binding.buffer;
            const DrawSrvKey key{object, object->generation, texture ? object->cpuHandle.ptr : 0,
                                 texture ? 0 : binding.offset, texture ? 0 : binding.length,
                                 texture ? 0 : binding.texelFormat};
            keys[index++] = key;
            mix(std::hash<Dx12Object*>{}(key.object));
            mix(key.generation);
            mix(key.viewHandle);
            mix(static_cast<size_t>(key.offset));
            mix(static_cast<size_t>(key.length));
            mix(static_cast<size_t>(key.format));
        }
        auto& tables = context->drawSrvTables;
        const size_t first = hash % tables.size();
        for (size_t distance = 0; distance < 8; ++distance) {
            auto& candidate = tables[(first + distance) % tables.size()];
            if (candidate.heapEpoch != heapEpoch) {
                entry = &candidate;
                break;
            }
            if (candidate.hash == hash && candidate.count == count && candidate.terrainHeap == terrain &&
                std::equal(keys.begin(), keys.begin() + count, candidate.views.begin()))
                return candidate.gpu;
        }
        if (!entry) entry = &tables[first];
    }
    const auto allocated = terrain ? allocateSharedGraphicsDescriptors(context, count)
                                   : allocateDrawDescriptors(context, count);
    if (!allocated) return std::unexpected(allocated.error());
    auto descriptor = allocated->cpu;
    for (const auto& binding : bindings) {
        if (binding.type == 0) continue;
        if (binding.type == 1) {
            if (!binding.view || !binding.view->hasSrvDesc || !binding.view->sourceTexture ||
                !binding.view->cpuHandle.ptr)
                return mcdr::err("pushDescriptors", "missing texture view for SRV");
            frame_calls::copyDescriptorsSimple(gCtx.device, 1, descriptor, binding.view->cpuHandle,
                                               D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        } else {
            if (binding.type != 2 || !binding.buffer || binding.buffer->kind != Dx12Object::Kind::Buffer ||
                !binding.buffer->resource)
                return mcdr::err("pushDescriptors", "invalid texel buffer handle");
            const auto description = bufferSrvDescription(binding.buffer, binding.offset, binding.length,
                                                          binding.texelFormat);
            if (!description) return std::unexpected(description.error());
            frame_calls::createShaderResourceView(gCtx.device, binding.buffer->resource.Get(), &*description, descriptor);
        }
        descriptor.ptr += gCtx.drawInc;
    }
    if (entry) {
        if (context->drawHeapEpoch != heapEpoch)
            entry = &context->drawSrvTables[hash % context->drawSrvTables.size()];
        entry->heapEpoch = context->drawHeapEpoch;
        entry->hash = hash;
        entry->count = count;
        entry->terrainHeap = terrain;
        entry->gpu = allocated->gpu;
        std::copy_n(keys.begin(), count, entry->views.begin());
    }
    return allocated->gpu;
}

mcdr::Result<void> bindRegisteredDescriptors(CommandContext* context, std::span<const mcdr_binding_slot> bindings,
                                             DescriptorBindPoint point) {
    UINT parameter = 0;
    auto* list = context->commandList;
    const bool compute = point == DescriptorBindPoint::Compute;
    const auto table = [&](D3D12_GPU_DESCRIPTOR_HANDLE slot) {
        if (compute) frame_calls::setComputeRootDescriptorTable(list, parameter++, slot);
        else frame_calls::setGraphicsRootDescriptorTable(list, parameter++, slot);
    };
    for (const auto& binding : bindings) {
        if (binding.type == MCDR_BINDING_TERRAIN_CONSTANTS_V1) {
            if (compute) return mcdr::err("bindRegisteredDescriptors", "Terrain constants require graphics");
            constexpr std::array<UINT, kTerrainConstantsDwords> zeros{};
            frame_calls::record(FrameCall::ResourceBinds);
            list->SetGraphicsRoot32BitConstants(parameter++, kTerrainConstantsDwords, zeros.data(), 0);
            continue;
        }
        if (binding.type == 3) {
            table(binding.view->gpuHandle);
            continue;
        }
        if (binding.type == 4) {
            frame_calls::record(FrameCall::ResourceBinds);
            if (compute) list->SetComputeRootUnorderedAccessView(parameter++, binding.buffer->bufferAddress);
            else list->SetGraphicsRootUnorderedAccessView(parameter++, binding.buffer->bufferAddress);
            continue;
        }
        if (binding.type == 5) {
            frame_calls::record(FrameCall::ResourceBinds);
            if (compute) list->SetComputeRootShaderResourceView(parameter++, binding.buffer->bufferAddress);
            else list->SetGraphicsRootShaderResourceView(parameter++, binding.buffer->bufferAddress);
            continue;
        }
        if (binding.type == 0) {
            const auto address = binding.buffer->bufferAddress + static_cast<UINT64>(binding.offset);
            if (compute) frame_calls::setComputeRootConstantBufferView(list, parameter++, address);
            else frame_calls::setGraphicsRootConstantBufferView(list, parameter++, address);
            continue;
        }
        if (binding.type == 1) {
            if (const auto checked = validateRegisteredTexture(binding); !checked) return checked;
            const auto sampler = binding.sampler ? binding.sampler->gpuHandle :
                gCtx.samplerHeap->GetGPUDescriptorHandleForHeapStart();
            table(binding.view->gpuHandle);
            table(sampler);
            retainObjectForRecording(context, binding.view);
            retainObjectForRecording(context, binding.sampler);
            continue;
        }
        const auto slot = persistentBufferSrv(binding);
        if (!slot) return std::unexpected(slot.error());
        auto descriptor = gCtx.srvHeap->GetGPUDescriptorHandleForHeapStart();
        descriptor.ptr += static_cast<UINT64>(*slot) * gCtx.srvInc;
        table(descriptor);
    }
    return {};
}

mcdr::Result<void> bindRegisteredGraphics(CommandContext* context, std::span<const mcdr_binding_slot> bindings,
                                           std::vector<GraphicsResourceRange>& reads) {
    if (const auto bound = bindRegisteredDescriptors(context, bindings, DescriptorBindPoint::Graphics); !bound) {
        // Earlier root parameters may already refer to the rejected packet.
        context->graphicsDrawState.rootsDirty = true;
        context->registeredRangesApplied = false;
        return bound;
    }
    context->graphicsBindings.assign(bindings.begin(), bindings.end());
    if (&reads != &context->graphicsBindingReadCache) context->graphicsBindingReadCache.swap(reads);
    context->graphicsBindingReadCacheValid = true;
    context->registeredRangesApplied = true;
    context->graphicsBindingsValid = true;
    context->graphicsDrawState.rootsDirty = false;
    return {};
}

mcdr::Result<bool> restoreGraphicsState(CommandContext* context, DescriptorBindPoint point) {
    if (!context || !context->listOpen || !context->commandList || !context->currentPipeline)
        return mcdr::err("ensureGraphicsState",
                         "graphics state requires a bound pipeline and open recording");
    const bool ordinary = context->currentPipeline->ordinaryBindless;
    const bool registered = context->currentPipeline->registeredGraphics;
    if (const auto bound = bindGraphicsPipelineHeaps(context, *context->currentPipeline); !bound)
        return std::unexpected(bound.error());
    auto& state = context->graphicsDrawState;
    const bool dirty = state.dirty || !context->cachedPso;
    if (!dirty && !state.rootsDirty) return false;
    if (dirty) {
        if (const auto result = setPipeline(context, context->currentPipeline, context->graphicsHasDepth); !
            result)
            return std::unexpected(result.error());
        if (state.viewportValid) context->commandList->RSSetViewports(1, &state.viewport);
        if (state.scissorValid) context->commandList->RSSetScissorRects(1, &state.scissor);
        restoreGraphicsInputAssembly(context);
        state.dirty = false;
        state.rootsDirty = true;
    }
    if (point == DescriptorBindPoint::Graphics && context->graphicsBindingsValid && registered) {
        const auto rebound = bindRegisteredDescriptors(context, context->graphicsBindings, point);
        if (!rebound) return std::unexpected(rebound.error());
    } else if (point == DescriptorBindPoint::Graphics && context->graphicsBindingsValid) {
        if (!ordinary && context->graphicsBindingTable.ptr && context->graphicsBindingTableEpoch != context->
            drawHeapEpoch) {
            const auto table = drawSrvTable(context, context->graphicsBindings,
                                            static_cast<UINT>(
                                                context->graphicsBindings.size() - context->graphicsCbvCount),
                                            point);
            if (!table) return std::unexpected(table.error());
            context->graphicsBindingTable = *table;
            context->graphicsBindingTableEpoch = context->drawHeapEpoch;
        }
        const UINT cbvCount = ordinary ? std::min(context->graphicsCbvCount, kOrdinaryRootCbvs)
                                       : context->graphicsCbvCount;
        for (UINT index = 0; index < cbvCount; ++index)
            frame_calls::setGraphicsRootConstantBufferView(context->commandList, index, context->graphicsCbvs[index]);
        if (context->graphicsBindingTable.ptr)
            frame_calls::setGraphicsRootDescriptorTable(context->commandList,
                ordinary ? kOrdinaryExtraCbvs : cbvCount, context->graphicsBindingTable);
        if (ordinary && context->graphicsMaterialTable) {
            frame_calls::setGraphicsRootConstantBufferView(context->commandList, kOrdinarySrvIndices,
                                                                    context->graphicsMaterialTable);
            context->commandList->SetGraphicsRoot32BitConstants(kOrdinaryMaterialIndex, 1,
                                                                 &context->graphicsMaterialIndex, 0);
        }
    }
    if (state.pushConstantsValid && state.pushConstantBytes > 0 &&
        state.pushRoot == context->currentPipeline->rootSignature.Get()) {
        context->commandList->SetGraphicsRoot32BitConstants(context->currentPipeline->pushConstantParam,
                                                            state.pushConstantBytes / 4,
                                                            state.pushConstants.data(), 0);
    }
    if (point == DescriptorBindPoint::Graphics) state.rootsDirty = false;
    return true;
}

}

mcdr::Result<void> clearStorage(CommandContext* context, Dx12Object* storage) {
    constexpr auto operation = "clearStorage";
    if (!context || context->inRenderPass || !context->listOpen || !context->commandList)
        return mcdr::err(operation, "Storage clear requires an open list outside a render pass");
    if (!storage || !storage->resource || !storage->cpuHandle.ptr || !storage->gpuHandle.ptr)
        return mcdr::err(operation, "Missing storage descriptor");
    const bool buffer = storage->kind == Dx12Object::Kind::Buffer && (storage->usage & kBufferUavUsage);
    if (!buffer && (storage->kind != Dx12Object::Kind::Texture || !(storage->usage & 32)))
        return mcdr::err(operation, "Expected a storage texture or buffer");
    const auto format = storage->dxgiFormat;
    const bool integer = buffer || format == DXGI_FORMAT_R32_UINT || format == DXGI_FORMAT_R16_UINT ||
                         format == DXGI_FORMAT_R8_UINT;
    if (!integer && format != DXGI_FORMAT_R8G8B8A8_UNORM && format != DXGI_FORMAT_R16G16B16A16_FLOAT)
        return mcdr::err(operation, "Unsupported storage clear format");
    if (auto bound = bindOrdinaryDescriptorHeaps(context); !bound) return bound;
    retainObjectForRecording(context, storage);
    auto* resource = storage->resource.Get();
    TransitionBatch batch(*context);
    if (auto changed = batch.transition({resource, 0, 1, buffer ? 1u : storage->textureLayout.subresources,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS}); !changed) return changed;
    batch.flush();
    if (integer) {
        constexpr UINT zeros[4]{};
        context->commandList->ClearUnorderedAccessViewUint(storage->gpuHandle, storage->cpuHandle, resource,
                                                           zeros, 0, nullptr);
    } else {
        constexpr float zeros[4]{};
        context->commandList->ClearUnorderedAccessViewFloat(storage->gpuHandle, storage->cpuHandle, resource,
                                                            zeros, 0, nullptr);
    }
    batch.orderUav(resource);
    return {};
}

mcdr::Result<void> dispatchComputeDxil(CommandContext* context, Dx12Pipeline* pipeline, const void* bindings,
                                       int32_t count, int32_t x, int32_t y, int32_t z) {
    constexpr auto operation = "dispatchComputeDxil";
    if (!context || context->inRenderPass || !context->listOpen || !context->commandList)
        return mcdr::err(operation, "Dispatch requires an open list outside a render pass");
    if (!pipeline || !pipeline->computeState || count < 0 || (count && !bindings))
        return mcdr::err(operation, "Invalid compute pipeline or binding packet");
    const auto valid = [](int32_t n) { return n > 0 && n <= D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION; };
    if (!valid(x) || !valid(y) || !valid(z)) return mcdr::err(operation, "Invalid dispatch dimensions");
    const auto* slots = static_cast<const mcdr_binding_slot*>(bindings);
    auto& ranges = context->graphicsBindingReadScratch;
    ranges.clear();
    const auto size = static_cast<uint32_t>(count);
    if (auto result = bindingRanges(context, slots, size, ranges, pipeline); !result) return result;
    if (auto result = bindOrdinaryDescriptorHeaps(context); !result) return result;
    if (auto result = applyGraphicsRanges(context, ranges); !result) return result;
    if (retainRecordingReference(context->retainedGraphicsPipelines[context->currentListSlot], pipeline)) {
        pipeline->lifetimeReferences.fetch_add(1, std::memory_order_relaxed);
        frame_calls::record(FrameCall::PipelineRetains);
    }
    invalidateGraphicsInputBindings(context, false);
    auto* list = context->commandList;
    frame_calls::setPipelineState(list, pipeline->computeState.Get());
    list->SetComputeRootSignature(pipeline->rootSignature.Get());
    if (auto result = bindRegisteredDescriptors(context, {slots, size}, DescriptorBindPoint::Compute); !result)
        return result;
    frame_calls::dispatch(list, static_cast<UINT>(x), static_cast<UINT>(y), static_cast<UINT>(z));
    if (pipeline->writesStorage) TransitionBatch(*context).orderUav(nullptr);
    return {};
}

mcdr::Result<std::pair<D3D12_GPU_VIRTUAL_ADDRESS, UINT>> uploadGraphicsMaterial(
    CommandContext* context, const GpuMaterialRecord& material) {
    auto& pages = context->graphicsMaterialPages[context->currentListSlot];
    const UINT pageIndex = context->nextGraphicsMaterialEntry / kGraphicsMaterialRecordsPerPage;
    if (pageIndex == pages.size()) {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = gCtx.caps.writeOnlyUploadHeap();
        D3D12_RESOURCE_DESC description{};
        description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        description.Width = kGraphicsMaterialPageBytes;
        description.Height = 1;
        description.DepthOrArraySize = 1;
        description.MipLevels = 1;
        description.SampleDesc.Count = 1;
        description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        CommandContext::GraphicsMaterialPage page;
        const HRESULT status = frame_calls::createCommittedResource(
            gCtx.device, &heap, D3D12_HEAP_FLAG_NONE, &description, D3D12_RESOURCE_STATE_GENERIC_READ,
            nullptr, IID_PPV_ARGS(&page.resource));
        if (FAILED(status)) return mcdr::err("uploadGraphicsMaterial", formatBackendResult(status));
        constexpr D3D12_RANGE readRange{};
        void* mapped = nullptr;
        const HRESULT mapStatus = page.resource->Map(0, &readRange, &mapped);
        if (FAILED(mapStatus)) return mcdr::err("uploadGraphicsMaterial", formatBackendResult(mapStatus));
        page.mapped = static_cast<std::byte*>(mapped);
        pages.push_back(std::move(page));
    }
    auto& page = pages[pageIndex];
    page.lastRecording = context->materialRecording[context->currentListSlot];
    const UINT index = context->nextGraphicsMaterialEntry++ % kGraphicsMaterialRecordsPerPage;
    memcpy(page.mapped + static_cast<size_t>(index) * sizeof(GpuMaterialRecord), &material,
           sizeof(GpuMaterialRecord));
    return std::pair{page.resource->GetGPUVirtualAddress(), index};
}

mcdr::Result<bool> ensureGraphicsState(void* rawContext) {
    return restoreGraphicsState(static_cast<CommandContext*>(rawContext), DescriptorBindPoint::Graphics);
}

mcdr::Result<void> pushDescriptors(void* rawContext, const void* rawBindings, UINT bindingCount,
                                   DescriptorBindPoint point) {
    frame_calls::record(FrameCall::PushDescriptors);
    auto* context = static_cast<CommandContext*>(rawContext);
    if (!context || !context->listOpen || !context->commandList || (!rawBindings && bindingCount != 0))
        return mcdr::err("pushDescriptors", "descriptor packet requires an open recording and valid count");
    const std::span<const mcdr_binding_slot> bindings{static_cast<const mcdr_binding_slot*>(rawBindings),
                                                      bindingCount};
    const bool tracked = point == DescriptorBindPoint::Graphics;
    const bool graphics = point != DescriptorBindPoint::Compute;
    auto& bindingReads = context->graphicsBindingReadScratch;
    bool reuseIndices = false;
    bool reuseReads = false;
    bool reuseRegistered = false;
    struct RegisteredCbvChange {
        UINT bindingIndex;
        UINT rootParameter;
    };
    std::array<RegisteredCbvChange, D3D12_MAX_ROOT_COST / kRootDescriptorDwords> cbvChanges;
    UINT cbvChangeCount = 0;
    if (tracked) {
        if (!context->currentPipeline)
            return mcdr::err("pushDescriptors", "descriptor packet requires a bound graphics pipeline");
        context->storageWritesPending |= context->currentPipeline->writesStorage;
        if (context->graphicsBindingsValid && bindings.size() == context->graphicsBindings.size() &&
            context->graphicsBindingRoot == context->currentPipeline->rootSignature.Get()) {
            bool samePacket = true;
            reuseIndices = context->currentPipeline->ordinaryBindless;
            reuseRegistered = context->currentPipeline->registeredGraphics;
            reuseReads = context->graphicsBindingReadCacheValid;
            UINT parameter = 0;
            for (UINT index = 0; index < bindingCount; ++index) {
                const auto& binding = bindings[index];
                const auto& previous = context->graphicsBindings[index];
                const UINT rootParameter = parameter;
                if (reuseRegistered) parameter += registeredBindingParameterCount(binding.type);
                if (sameBinding(binding, previous)) continue;
                samePacket = false;
                if ((!reuseIndices && !reuseRegistered) || binding.type != 0 || previous.type != 0) {
                    reuseIndices = false;
                    reuseRegistered = false;
                    reuseReads = false;
                    break;
                }
                if (binding.buffer != previous.buffer) {
                    reuseReads = false;
                } else if (reuseRegistered) {
                    if (!validConstantRange(binding))
                        return mcdr::err("pushDescriptors", "Invalid registered CBV range");
                    cbvChanges[cbvChangeCount++] = {index, rootParameter};
                }
            }
            if (samePacket && reuseReads) {
                if (!reuseRegistered || !context->registeredRangesApplied) {
                    if (const auto result = applyGraphicsRanges(context, context->graphicsBindingReadCache); !result)
                        return result;
                    context->registeredRangesApplied = reuseRegistered;
                }
                if (const auto result = ensureGraphicsState(context); !result) return std::unexpected(result.error());
                return {};
            }
        }
        const auto ready = restoreGraphicsState(context, DescriptorBindPoint::GraphicsDeclared);
        if (!ready) return std::unexpected(ready.error());
        reuseRegistered = reuseRegistered && !*ready && context->graphicsBindingsValid;
        reuseReads = reuseReads && context->graphicsBindingReadCacheValid;
        if (!reuseReads) {
            bindingReads.clear();
            if (const auto result = bindingRanges(context, bindings.data(), bindingCount, bindingReads,
                                                   context->currentPipeline);
                !result) return result;
        }
        if (!reuseRegistered || !reuseReads || !context->registeredRangesApplied) {
            const auto& reads = reuseReads ? context->graphicsBindingReadCache : bindingReads;
            if (const auto result = applyGraphicsRanges(context, reads); !result) return result;
        }
    }
    if (tracked && context->currentPipeline->registeredGraphics) {
        if (reuseRegistered && reuseReads && !context->graphicsDrawState.rootsDirty) {
            for (const auto& change : std::span{cbvChanges.data(), cbvChangeCount}) {
                const auto& binding = bindings[change.bindingIndex];
                frame_calls::setGraphicsRootConstantBufferView(context->commandList,
                    change.rootParameter, binding.buffer->bufferAddress + static_cast<UINT64>(binding.offset));
                context->graphicsBindings[change.bindingIndex] = binding;
            }
            context->registeredRangesApplied = true;
            return {};
        }
        return bindRegisteredGraphics(context, bindings, reuseReads ? context->graphicsBindingReadCache : bindingReads);
    }
    UINT srvCount = 0;
    UINT cbvCount = 0;
    decltype(context->graphicsCbvs) addresses;
    for (const auto& binding : bindings) {
        if (binding.type != 0) {
            ++srvCount;
            continue;
        }
        const auto* buffer = binding.buffer;
        if (!buffer || buffer->kind != Dx12Object::Kind::Buffer || !buffer->resource ||
            binding.offset < 0 || binding.offset >= buffer->size || binding.length < 0 ||
            binding.length > buffer->size - binding.offset || cbvCount >= addresses.size())
            return mcdr::err("pushDescriptors", "CBV handle, range or alignment is invalid");
        const auto address = buffer->bufferAddress + static_cast<UINT64>(binding.offset);
        if (address % 256 != 0) return mcdr::err("pushDescriptors", "CBV address is not 256-byte aligned");
        addresses[cbvCount++] = address;
    }
    const bool ordinary = tracked && context->currentPipeline->ordinaryBindless;
    const auto table = ordinary
        ? (cbvCount > kOrdinaryRootCbvs
            ? writeOrdinaryExtraCbvs(context, bindings, cbvCount)
            : mcdr::Result<D3D12_GPU_DESCRIPTOR_HANDLE>{D3D12_GPU_DESCRIPTOR_HANDLE{}})
        : drawSrvTable(context, bindings, srvCount, point);
    if (!table) return std::unexpected(table.error());
    D3D12_GPU_VIRTUAL_ADDRESS materialAddress = reuseIndices ? context->graphicsMaterialTable : 0;
    UINT materialIndex = reuseIndices ? context->graphicsMaterialIndex : 0;
    if (ordinary && srvCount != 0 && !materialAddress) {
        if (srvCount > kOrdinaryBindings) return mcdr::err("pushDescriptors", "too many ordinary SRVs");
        GpuMaterialRecord material{};
        UINT index = 0;
        for (const auto& binding : bindings) {
            if (binding.type == 0) continue;
            auto& srv = material.srvIndices[index / 4][index % 4];
            if (binding.type == 1) {
                if (binding.view->descSlot < 0 || !binding.view->gpuHandle.ptr)
                    return mcdr::err("pushDescriptors", "Texture SRV has no persistent descriptor");
                srv = static_cast<UINT>(binding.view->descSlot);
                if (!binding.sampler) {
                    material.samplerIndices[index / 4][index % 4] = 0;
                } else {
                    if (binding.sampler->kind != Dx12Object::Kind::Sampler ||
                        binding.sampler->descSlot < 0)
                        return mcdr::err("pushDescriptors", "Texture sampler has no persistent descriptor");
                    material.samplerIndices[index / 4][index % 4] =
                        static_cast<UINT>(binding.sampler->descSlot);
                }
            } else {
                const auto slot = persistentBufferSrv(binding);
                if (!slot) return std::unexpected(slot.error());
                srv = *slot;
            }
            ++index;
        }
        const auto uploaded = uploadGraphicsMaterial(context, material);
        if (!uploaded) return std::unexpected(uploaded.error());
        materialAddress = uploaded->first;
        materialIndex = uploaded->second;
    }
    const bool rebind = !tracked || !context->graphicsBindingsValid || context->graphicsDrawState.rootsDirty;
    const UINT rootCbvCount = ordinary ? std::min(cbvCount, kOrdinaryRootCbvs) : cbvCount;
    for (UINT parameter = 0; parameter < rootCbvCount; ++parameter) {
        if (!rebind && parameter < context->graphicsCbvCount &&
            addresses[parameter] == context->graphicsCbvs[parameter])
            continue;
        if (graphics) frame_calls::setGraphicsRootConstantBufferView(context->commandList, parameter, addresses[parameter]);
        else frame_calls::setComputeRootConstantBufferView(context->commandList, parameter, addresses[parameter]);
    }
    if (table->ptr && (rebind || cbvCount != context->graphicsCbvCount ||
                       table->ptr != context->graphicsBindingTable.ptr)) {
        if (graphics) frame_calls::setGraphicsRootDescriptorTable(context->commandList,
            ordinary ? kOrdinaryExtraCbvs : cbvCount, *table);
        else frame_calls::setComputeRootDescriptorTable(context->commandList, cbvCount, *table);
    }
    if (materialAddress && (rebind || materialAddress != context->graphicsMaterialTable))
        frame_calls::setGraphicsRootConstantBufferView(context->commandList, kOrdinarySrvIndices, materialAddress);
    if (ordinary && materialAddress && (rebind || !context->graphicsMaterialValid ||
                                        materialIndex != context->graphicsMaterialIndex ||
                                        materialAddress != context->graphicsMaterialTable))
        context->commandList->SetGraphicsRoot32BitConstants(kOrdinaryMaterialIndex, 1, &materialIndex, 0);
    if (point != DescriptorBindPoint::GraphicsDeclared && !reuseReads) {
        for (const auto& binding : bindings) {
            retainObjectForRecording(context, binding.type == 1 ? binding.view : binding.buffer);
            if (binding.type == 1) retainObjectForRecording(context, binding.sampler);
        }
    }
    if (tracked) {
        std::copy_n(addresses.begin(), cbvCount, context->graphicsCbvs.begin());
        context->graphicsCbvCount = cbvCount;
        context->graphicsBindingTable = *table;
        context->graphicsBindingTableEpoch = context->drawHeapEpoch;
        context->graphicsMaterialTable = materialAddress;
        context->graphicsMaterialIndex = materialIndex;
        context->graphicsMaterialValid = materialAddress != 0;
        context->graphicsBindings.assign(bindings.begin(), bindings.end());
        if (!reuseReads) context->graphicsBindingReadCache.swap(bindingReads);
        context->graphicsBindingReadCacheValid = true;
        context->graphicsBindingsValid = true;
        context->graphicsDrawState.rootsDirty = false;
    } else if (graphics) {
        context->graphicsDrawState.rootsDirty = true;
    }
    return {};
}

namespace {

// Buffer ranges occupy a single subresource. The descriptor ranges seed the same table as IA and CBV reads.
class IndexedBufferReads {
    std::vector<size_t>& slots;
    std::vector<GraphicsResourceRange>& ranges;

    size_t& locate(ID3D12Resource* resource) const {
        const auto address = reinterpret_cast<uintptr_t>(resource);
        const auto mask = slots.size() - 1;
        size_t index = ((address >> 4) ^ (address >> 12)) & mask;
        while (slots[index] && ranges[slots[index] - 1].object->resource.Get() != resource)
            index = (index + 1) & mask;
        return slots[index];
    }

    void rebuild() {
        auto capacity = std::max(size_t{32}, slots.size());
        while (ranges.size() >= capacity / 2) capacity *= 2;
        slots.assign(capacity, 0);
        for (size_t index = 0; index < ranges.size(); ++index) {
            auto* object = ranges[index].object;
            if (object->kind == Dx12Object::Kind::Buffer) locate(object->resource.Get()) = index + 1;
        }
    }

public:
    explicit IndexedBufferReads(CommandContext& context)
        : slots(context.indexedBufferSlots), ranges(context.graphicsInputRanges) {
        ranges = context.graphicsBindingReadScratch;
        rebuild();
    }

    mcdr::Result<void> add(Dx12Object* buffer, uint32_t state) {
        if (ranges.size() >= slots.size() / 2) rebuild();
        auto& entry = locate(buffer->resource.Get());
        if (entry) {
            auto& range = ranges[entry - 1];
            if (range.state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
                return mcdr::err("graphicsInputs", "Storage buffer overlaps another binding");
            range.state |= state;
            return {};
        }
        ranges.push_back({buffer, 0, 1, isUploadHeap(buffer->heapType)
            ? static_cast<uint32_t>(D3D12_RESOURCE_STATE_GENERIC_READ) : state});
        entry = ranges.size();
        return {};
    }
};

}

mcdr::Result<void> prepareIndexedDrawBatch(CommandContext* context, IndexedDrawBatch& batch,
                                          const void* rawBindings, UINT bindingCount) {
    constexpr auto operation = "prepareIndexedDrawBatch";
    if (!context || !context->listOpen || !context->inRenderPass || !context->commandList ||
        context->recordingFailed.load(std::memory_order_acquire) || !context->currentPipeline ||
        !context->currentPipeline->registeredGraphics || !context->currentPipeline->graphicsBindingLayoutKnown ||
        context->currentPipeline->isMesh || context->currentPipeline->terrainIndexedSignature) {
        return mcdr::err(operation, "Indexed batch requires an open pass and a registered IA pipeline");
    }
    const auto& types = context->currentPipeline->graphicsBindingTypes;
    if (bindingCount != types.size() || bindingCount > batch.constantParameters.size())
        return mcdr::err(operation, "Shared bindings differ from the registered layout");

    auto& firstBindings = batch.firstBindings;
    std::array<UINT, D3D12_MAX_ROOT_COST> parameters{};
    const std::span sharedBindings{static_cast<const mcdr_binding_slot*>(rawBindings), bindingCount};
    std::ranges::copy(sharedBindings, firstBindings.begin());
    UINT parameter = 0;
    for (UINT slot = 0; slot < bindingCount; ++slot) {
        if (firstBindings[slot].type != types[slot])
            return mcdr::err(operation, "Shared binding type differs from the registered layout");
        parameters[slot] = parameter;
        parameter += registeredBindingParameterCount(types[slot]);
    }
    for (size_t index = 0; index < batch.constantSlots.size(); ++index) {
        const auto slot = static_cast<UINT>(batch.constantSlots[index]);
        if (slot >= bindingCount || types[slot] != 0 || parameters[slot] == UINT_MAX)
            return mcdr::err(operation, "Invalid or repeated constant slot");
        batch.constantParameters[index] = parameters[slot];
        parameters[slot] = UINT_MAX;
        auto& binding = firstBindings[slot];
        const auto& firstConstant = batch.constants[index];
        binding.buffer = firstConstant.buffer;
        binding.offset = firstConstant.offset;
        binding.length = firstConstant.length;
    }

    auto& descriptors = context->graphicsBindingReadScratch;
    descriptors.clear();
    if (const auto result = bindingRanges(context, firstBindings.data(), bindingCount, descriptors,
                                           context->currentPipeline); !result) return result;
    IndexedBufferReads reads(*context);
    const auto& strides = context->currentPipeline->vertexStrides;
    for (size_t slot = 1; slot < strides.size(); ++slot) {
        if (!strides[slot]) continue;
        auto* vertex = context->graphicsVertexBuffers[slot];
        if (!validGraphicsInputBuffer(vertex)) return mcdr::err(operation, "Missing vertex input");
        if (const auto result = reads.add(vertex, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER); !result)
            return result;
    }
    Dx12Object* previousVertex = nullptr;
    Dx12Object* previousIndex = nullptr;
    batch.sharedIndexBuffer = batch.draws.front().indexBuffer;
    for (const auto& draw : batch.draws) {
        if (draw.vertexBytes <= 0) return mcdr::err(operation, "Vertex range must have a positive size");
        if (const auto bytes = checkedVertexBufferBytes(draw.vertexBuffer, draw.vertexOffset, draw.vertexBytes);
            !bytes) return std::unexpected(bytes.error());
        if (!validIndexBuffer(draw.indexBuffer) || draw.firstIndex < 0 || draw.indexCount < 0 ||
            static_cast<int64_t>(draw.firstIndex) + draw.indexCount >
                draw.indexBuffer->size / static_cast<int64_t>(sizeof(uint32_t))) {
            return mcdr::err(operation, "Index range exceeds the bound R32_UINT buffer");
        }
        if (draw.indexBuffer != batch.sharedIndexBuffer) batch.sharedIndexBuffer = nullptr;
        batch.writesDepth |= draw.indexCount != 0;
        if (draw.vertexBuffer != previousVertex) {
            if (const auto result = reads.add(draw.vertexBuffer, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
                !result) return result;
            previousVertex = draw.vertexBuffer;
        }
        if (draw.indexBuffer != previousIndex) {
            if (const auto result = reads.add(draw.indexBuffer, D3D12_RESOURCE_STATE_INDEX_BUFFER); !result)
                return result;
            previousIndex = draw.indexBuffer;
        }
    }
    const auto columns = batch.constantSlots.size();
    for (size_t column = 0; column < columns; ++column) {
        auto* previous = batch.constants[column].buffer;
        for (auto index = column + columns; index < batch.constants.size(); index += columns) {
            const auto& constant = batch.constants[index];
            if (constant.buffer != previous) {
                if (!validGraphicsInputBuffer(constant.buffer)) return mcdr::err(operation, "Invalid constant buffer");
                if (const auto result = reads.add(constant.buffer, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
                    !result) return result;
                previous = constant.buffer;
            }
            if (!validConstantRange({.buffer = constant.buffer, .offset = constant.offset, .length = constant.length}))
                return mcdr::err(operation, "Constant range or alignment is invalid");
        }
    }
    return {};
}

mcdr::Result<void> preparePersistentIndexedDrawBatch(CommandContext* context,
    const PersistentIndexedBatch& cached, IndexedDrawBatch& batch, const void* rawBindings, UINT bindingCount) {
    constexpr auto operation = "preparePersistentIndexedDrawBatch";
    if (!context || !context->listOpen || !context->inRenderPass || !context->commandList ||
        context->recordingFailed.load(std::memory_order_acquire) || !context->currentPipeline ||
        !context->currentPipeline->registeredGraphics || !context->currentPipeline->graphicsBindingLayoutKnown ||
        context->currentPipeline->isMesh || context->currentPipeline->terrainIndexedSignature) {
        return mcdr::err(operation, "Indexed batch requires an open pass and a registered IA pipeline");
    }
    const auto& pipeline = *context->currentPipeline;
    if (cached.pipelineGeneration != pipeline.shaderGeneration ||
        cached.rootSignature.Get() != pipeline.rootSignature.Get())
        return mcdr::err(operation, "Persistent batch belongs to another graphics pipeline");
    const auto& types = pipeline.graphicsBindingTypes;
    if (bindingCount != types.size() || bindingCount > batch.constantParameters.size() ||
        !std::ranges::equal(batch.constantSlots, cached.constantSlots) ||
        batch.constants.size() != cached.constants.size() ||
        batch.draws.size() != cached.draws.size())
        return mcdr::err(operation, "Persistent batch layout is invalid");
    std::array<UINT, D3D12_MAX_ROOT_COST> parameters{};
    std::ranges::copy(std::span{static_cast<const mcdr_binding_slot*>(rawBindings), bindingCount},
                      batch.firstBindings.begin());
    UINT parameter = 0;
    for (UINT slot = 0; slot < bindingCount; ++slot) {
        if (batch.firstBindings[slot].type != types[slot])
            return mcdr::err(operation, "Shared binding type differs from the registered layout");
        parameters[slot] = parameter;
        parameter += registeredBindingParameterCount(types[slot]);
    }
    for (size_t index = 0; index < batch.constantSlots.size(); ++index) {
        const auto slot = static_cast<UINT>(batch.constantSlots[index]);
        if (slot >= bindingCount || types[slot] != 0 || parameters[slot] == UINT_MAX)
            return mcdr::err(operation, "Invalid or repeated constant slot");
        batch.constantParameters[index] = parameters[slot];
        parameters[slot] = UINT_MAX;
        const auto& constant = cached.constants[index];
        auto& binding = batch.firstBindings[slot];
        binding.buffer = constant.buffer;
        binding.offset = constant.offset;
        binding.length = constant.length;
    }
    auto& ranges = context->graphicsInputRanges;
    ranges.clear();
    if (const auto result = bindingRanges(context, batch.firstBindings.data(), bindingCount, ranges,
                                          context->currentPipeline); !result) return result;
    if (const auto result = mergeGraphicsReads(context, ranges, cached.fixedReads); !result) return result;
    return {};
}

namespace {

D3D12_CPU_DESCRIPTOR_HANDLE drawHeapCpuSlot(UINT slot) {
    D3D12_CPU_DESCRIPTOR_HANDLE h = gCtx.drawHeap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<SIZE_T>(slot) * gCtx.drawInc;
    return h;
}

mcdr::Result<void> drawHeapSlotInRange(UINT slot, const char* where) {
    if (!gCtx.drawHeap || !gCtx.device) {
        return mcdr::err(where, std::string(where) + ": drawHeap/device not ready");
    }
    if (slot >= gCtx.drawHeap->GetDesc().NumDescriptors) {
        return mcdr::err(where, std::string(where) + ": slot out of range");
    }
    return {};
}

}

mcdr::Result<void> writeCBVToDrawHeap(const UINT& slot, const Dx12Object*& buf, const long long& offset,
                                      const long long& size) {
    if (auto r = drawHeapSlotInRange(slot, "writeCBVToDrawHeap"); !r) return r;
    if (!buf || buf->kind != Dx12Object::Kind::Buffer || !buf->resource) {
        return mcdr::err("writeCBVToDrawHeap", "writeCBVToDrawHeap: invalid buffer");
    }
    D3D12_CONSTANT_BUFFER_VIEW_DESC cbv;
    cbv.BufferLocation = buf->bufferAddress + static_cast<UINT64>(offset);
    if (cbv.BufferLocation % 256ULL != 0) {
        return mcdr::err("writeCBVToDrawHeap", std::string("writeCBVToDrawHeap: CBV is not 256-byte aligned"
                                                   " (buffer offset=") +
                                               std::to_string(offset) + ")");
    }
    UINT64 cbvSize = static_cast<UINT64>(size);
    cbvSize = (cbvSize + 255) & ~255ULL;
    if (cbvSize == 0) cbvSize = 256;
    cbv.SizeInBytes = static_cast<UINT>(cbvSize);
    frame_calls::createConstantBufferView(gCtx.device, &cbv, drawHeapCpuSlot(slot));
    return {};
}

mcdr::Result<void> writeTextureSRVToDrawHeap(const UINT& slot, const Dx12Object*& view) {
    if (auto r = drawHeapSlotInRange(slot, "writeTextureSRVToDrawHeap"); !r) return r;
    if (!view || view->cpuHandle.ptr == 0) {
        return mcdr::err("writeTextureSRVToDrawHeap", "writeTextureSRVToDrawHeap: invalid texture view");
    }
    frame_calls::copyDescriptorsSimple(gCtx.device, 1, drawHeapCpuSlot(slot), view->cpuHandle,
                                       D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return {};
}

mcdr::Result<void> writeBufferSRVToDrawHeap(UINT slot, Dx12Object* buf, long long offset, long long length,
                                            int texelFormat) {
    if (auto r = drawHeapSlotInRange(slot, "writeBufferSRVToDrawHeap"); !r) return r;
    if (!buf || buf->kind != Dx12Object::Kind::Buffer || !buf->resource) {
        return mcdr::err("writeBufferSRVToDrawHeap", "writeBufferSRVToDrawHeap: invalid buffer");
    }
    auto description = bufferSrvDescription(buf, offset, length, texelFormat);
    if (!description) return std::unexpected(description.error());
    frame_calls::createShaderResourceView(gCtx.device, buf->resource.Get(), &description.value(), drawHeapCpuSlot(slot));
    return {};
}

namespace {

void writeRawBufferSRV(const D3D12_CPU_DESCRIPTOR_HANDLE& dst, Dx12Object* buf, long long offset,
                       long long length) {
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R32_TYPELESS;
    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Buffer.FirstElement = static_cast<UINT>(static_cast<UINT64>(offset) / 4ull);
    srv.Buffer.NumElements = static_cast<UINT>(static_cast<UINT64>(length) / 4ull);
    srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    frame_calls::createShaderResourceView(gCtx.device, buf->resource.Get(), &srv, dst);
}

long long remainingToEnd(const Dx12Object* buf, long long offset) {
    if (!buf || buf->size <= offset) return 0;
    return buf->size - offset;
}

}

namespace {

void prepareMeshBuffer(CommandContext* ctx, Dx12Object* obj, D3D12_RESOURCE_STATES state) {
    if (!isUploadHeap(obj->heapType)) transitionBufferTo(ctx, obj, state);
}

void markMeshColorTargets(CommandContext* ctx) {
    if (!ctx->currentPipeline || ctx->currentPipeline->rasterMotionWritesWorldColor) {
        for (size_t index = 0; index < ctx->activeColorTargets.size(); ++index) {
            if (index < ctx->activeColorTargetsTouched.size()) ctx->activeColorTargetsTouched[index] = true;
        }
        if (!ctx->activeColorTargets.empty()) ctx->colorTargetsWritten = true;
    }
}

}

mcdr::Result<void> drawMeshlets(CommandContext* ctx, Dx12Object* vertexBuffer, long long vertexOffset,
                                Dx12Object* sections, long long sectionsOffset, long long sectionsLength,
                                Dx12Object* meshlets, long long meshletsOffset, long long meshletsLength,
                                Dx12Object* globals, long long globalsOffset, int meshletCount) {
    constexpr auto kApi = "drawMeshlets";
    if (!ctx || !ctx->listOpen) {
        return mcdr::err(kApi, "meshletDispatch: no open command list");
    }
    if (!ctx->inRenderPass) {
        return mcdr::err(kApi, "meshletDispatch: no open render pass");
    }
    if (!ctx->currentPipeline || !ctx->currentPipeline->isMesh || ctx->currentPipeline->geometryParam == 0) {
        return mcdr::err(kApi, "meshletDispatch: current pipeline is not a mesh PSO with mesh extras");
    }
    if (const auto ready = ensureGraphicsState(ctx); !ready) return std::unexpected(ready.error());
    constexpr UINT maxGroups = 1u << 22;
    constexpr UINT dispatchRowWidth = 256u;
    if (meshletCount <= 0 || static_cast<UINT>(meshletCount) > maxGroups) {
        return mcdr::err(kApi, "meshletDispatch: group count must be in [1, 4194304]");
    }
    for (const Dx12Object* buf : {vertexBuffer, sections, meshlets, globals}) {
        if (!buf || buf->kind != Dx12Object::Kind::Buffer || !buf->resource) {
            return mcdr::err(kApi, "meshletDispatch: invalid buffer handle");
        }
    }
    const long long vbBytes = remainingToEnd(vertexBuffer, vertexOffset);
    const long long secBytes = sectionsLength > 0 ? sectionsLength : remainingToEnd(sections, sectionsOffset);
    const long long meshletBytes = meshletsLength > 0
                                       ? meshletsLength
                                       : remainingToEnd(meshlets, meshletsOffset);
    if (vbBytes < 4 || secBytes < 40 || secBytes % 8 != 0 || meshletBytes < 16 ||
        meshletBytes % 16 != 0 || meshletsOffset < 0 || meshletsOffset % 16 != 0) {
        return mcdr::err(kApi, "meshletDispatch: empty vertex/section/meshlet range");
    }
    if (sectionsLength > 0 && sectionsLength > remainingToEnd(sections, sectionsOffset)) {
        return mcdr::err(kApi, "meshletDispatch: sections range overflow");
    }
    if (meshletsLength > 0 && meshletsLength > remainingToEnd(meshlets, meshletsOffset)) {
        return mcdr::err(kApi, "meshletDispatch: meshlet range overflow");
    }

    constexpr UINT slotCount = 3u;
    if (ctx->nextDrawSlot > drawHeapCapacityFor(ctx) ||
        slotCount > drawHeapCapacityFor(ctx) - ctx->nextDrawSlot) {
        return mcdr::err(kApi, "meshletDispatch: draw descriptor heap exhausted for this frame");
    }

    prepareMeshBuffer(ctx, vertexBuffer,
                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                      D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    prepareMeshBuffer(ctx, sections,
                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                      D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    prepareMeshBuffer(ctx, meshlets,
                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                      D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    prepareMeshBuffer(ctx, globals, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);

    const UINT slot = drawHeapSlotFor(ctx, ctx->nextDrawSlot);
    const SIZE_T base = static_cast<SIZE_T>(slot) * gCtx.drawInc;
    D3D12_CPU_DESCRIPTOR_HANDLE cpuRoot = drawHeapFor(ctx)->GetCPUDescriptorHandleForHeapStart();
    cpuRoot.ptr += base;
    writeRawBufferSRV(cpuRoot, vertexBuffer, vertexOffset, vbBytes);
    cpuRoot.ptr += gCtx.drawInc;
    writeRawBufferSRV(cpuRoot, sections, sectionsOffset, secBytes);
    cpuRoot.ptr += gCtx.drawInc;
    writeRawBufferSRV(cpuRoot, meshlets, meshletsOffset, meshletBytes);
    ctx->nextDrawSlot += slotCount;

    D3D12_GPU_DESCRIPTOR_HANDLE gpuRoot = drawHeapFor(ctx)->GetGPUDescriptorHandleForHeapStart();
    gpuRoot.ptr += base;
    frame_calls::setGraphicsRootDescriptorTable(ctx->commandList, ctx->currentPipeline->geometryParam, gpuRoot);

    const D3D12_GPU_VIRTUAL_ADDRESS globalsVA =
        globals->bufferAddress + static_cast<UINT64>(globalsOffset);
    if (globalsVA % 256ULL != 0) {
        return mcdr::err(
            kApi, std::string("meshletDispatch: globals root CBV is not 256-byte aligned (offset=") +
                  std::to_string(globalsOffset) + ")");
    }
    frame_calls::setGraphicsRootConstantBufferView(ctx->commandList, ctx->currentPipeline->segmentParam, globalsVA);

    ComPtr<ID3D12GraphicsCommandList6> list6;
    if (FAILED(ctx->commandList->QueryInterface(IID_PPV_ARGS(&list6))) || !list6) {
        ctx->recordingFailed.store(true, std::memory_order_release);
        return mcdr::err(
            kApi, "meshletDispatch: ID3D12GraphicsCommandList6 is not available on this command list");
    }
    const UINT groupCount = static_cast<UINT>(meshletCount);
    const UINT groupsX = groupCount <= 65535u ? groupCount : dispatchRowWidth;
    const UINT groupsY = groupCount <= 65535u ? 1u : (groupCount + dispatchRowWidth - 1u) / dispatchRowWidth;
    d3d12_mc::frame_calls::record(d3d12_mc::FrameCall::Dispatches);
    list6->DispatchMesh(groupsX, groupsY, 1);
    recordDepthAttachmentDraw(ctx);
    markMeshColorTargets(ctx);
    return {};
}

namespace {

D3D12_VERTEX_BUFFER_VIEW indexedBatchVertexView(const mcdr_indexed_draw_v1& draw, UINT stride) noexcept {
    return {draw.vertexBuffer->bufferAddress + static_cast<UINT64>(draw.vertexOffset),
            static_cast<UINT>(draw.vertexBytes), stride};
}

CommandContext::OrderedIndexedArgument orderedIndexedArgument(const mcdr_indexed_draw_v1& draw,
    const mcdr_constant_buffer_range_v1& constant, UINT stride) noexcept {
    const auto view = indexedBatchVertexView(draw, stride);
    const auto cbv = constant.buffer->bufferAddress + static_cast<UINT64>(constant.offset);
    return {{static_cast<UINT>(view.BufferLocation), static_cast<UINT>(view.BufferLocation >> 32),
            view.SizeInBytes, view.StrideInBytes, static_cast<UINT>(cbv), static_cast<UINT>(cbv >> 32),
            static_cast<UINT>(draw.indexCount), 1u, static_cast<UINT>(draw.firstIndex), 0u, 0u}};
}

mcdr::Result<bool> recordOrderedIndexedBatch(CommandContext& context, const IndexedDrawBatch& batch, UINT stride) {
    using Argument = CommandContext::OrderedIndexedArgument;
    constexpr size_t minimumDraws = 4096;
    constexpr size_t maximumBytes = 8 * 1024 * 1024;
    constexpr size_t argumentBytes = sizeof(Argument);
    static_assert(argumentBytes == sizeof(D3D12_VERTEX_BUFFER_VIEW) + sizeof(D3D12_GPU_VIRTUAL_ADDRESS) +
                                   sizeof(D3D12_DRAW_INDEXED_ARGUMENTS));
    const auto* pipeline = context.currentPipeline;
    if (!gCtx.caps.gpuUploadHeap || context.orderedIndexedBatchRecorded || !pipeline->writesStorage ||
        !pipeline->vertexStrides[0] || !batch.sharedIndexBuffer || batch.constantSlots.size() != 1 ||
        pipeline->graphicsBindingRegisters[static_cast<UINT>(batch.constantSlots.front())] != kTerrainConstantsRegister ||
        batch.draws.size() < minimumDraws || batch.draws.size() > maximumBytes / argumentBytes) return false;

    const auto parameter = batch.constantParameters.front();
    auto& signature = context.orderedIndexedSignatures[context.currentListSlot];
    if (signature.root.Get() != pipeline->rootSignature.Get() || signature.parameter != parameter) {
        std::array<D3D12_INDIRECT_ARGUMENT_DESC, 3> arguments{};
        arguments[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW;
        arguments[0].VertexBuffer.Slot = 0;
        arguments[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW;
        arguments[1].ConstantBufferView.RootParameterIndex = parameter;
        arguments[2].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
        const D3D12_COMMAND_SIGNATURE_DESC description{static_cast<UINT>(argumentBytes),
            static_cast<UINT>(arguments.size()), arguments.data(), 0};
        ComPtr<ID3D12CommandSignature> command;
        const HRESULT status = gCtx.device->CreateCommandSignature(
            &description, pipeline->rootSignature.Get(), IID_PPV_ARGS(&command));
        if (status == E_OUTOFMEMORY) return false;
        if (FAILED(status)) return mcdr::err("orderedIndexedSignature", formatBackendResult(status));
        signature = {pipeline->rootSignature, std::move(command), parameter};
    }

    auto& cache = context.orderedIndexedArguments;
    UINT selected = context.lastOrderedIndexedArguments;
    auto packet = batch.persistent
        ? std::static_pointer_cast<CommandContext::OrderedIndexedArguments>(batch.persistentArguments)
        : (selected < cache.size() ? cache[selected] : nullptr);
    if (batch.persistent && (!packet || packet->rows.size() != batch.draws.size())) return false;
    // The ABI borrows mutable arrays. Compare actual arguments, including every GPU address, before reuse.
    const bool unchanged = batch.persistent || (packet && packet->rows.size() == batch.draws.size() &&
        std::ranges::equal(std::views::iota(size_t{0}, batch.draws.size()), packet->rows,
            [&](size_t index, const Argument& row) {
                return row == orderedIndexedArgument(batch.draws[index], batch.constants[index], stride);
            }));
    if (!unchanged) {
        packet.reset();
        selected = UINT_MAX;
        const auto bytes = batch.draws.size() * argumentBytes;
        for (UINT index = 0; index < cache.size(); ++index) {
            const auto& candidate = cache[index];
            if (candidate && candidate.use_count() != 1) continue;
            selected = index;
            if (candidate && static_cast<size_t>(candidate->buffer->size) >= bytes) break;
        }
        if (selected == UINT_MAX) return false;
        packet = cache[selected];
        if (!packet || static_cast<size_t>(packet->buffer->size) < bytes) {
            const auto capacity = std::min(maximumBytes, std::bit_ceil(bytes));
            const auto created = createBuffer(kMapWriteUsage | kPackGeometryUsage, static_cast<int64_t>(capacity));
            if (!created) {
                dbgLogDebug("Ordered arguments: allocation unavailable");
                return false;
            }
            auto buffer = std::shared_ptr<Dx12Object>(static_cast<Dx12Object*>(*created), destroyObject);
            const auto mapped = mapBuffer(buffer.get(), 0, static_cast<int64_t>(capacity), false, true);
            if (!mapped) return std::unexpected(mapped.error());
            packet = std::make_shared<CommandContext::OrderedIndexedArguments>();
            packet->buffer = std::move(buffer);
            packet->mapped = static_cast<std::byte*>(*mapped);
            cache[selected] = packet;
        }
        packet->rows.resize(batch.draws.size());
        for (size_t index = 0; index < batch.draws.size(); ++index)
            packet->rows[index] = orderedIndexedArgument(batch.draws[index], batch.constants[index], stride);
        std::memcpy(packet->mapped, packet->rows.data(), bytes);
    }

    packet->lastUse = context.fenceValue;
    if (!batch.persistent) context.lastOrderedIndexedArguments = selected;
    context.orderedIndexedBatchRecorded = true;
    context.recordingLeases[context.currentListSlot].push_back(packet);
    recordIndexBufferView(&context, batch.sharedIndexBuffer, DXGI_FORMAT_R32_UINT);
    frame_calls::executeIndirect(context.commandList, signature.command.Get(), static_cast<UINT>(batch.draws.size()),
                                 packet->buffer->resource.Get(), 0, nullptr, 0);

    // ExecuteIndirect clears the arguments it binds. V1 leaves the final IA view and CBV active.
    const auto& draw = batch.draws.back();
    const auto& constant = batch.constants.back();
    context.graphicsVertexBuffers[0] = nullptr;
    recordVertexBufferView(&context, 0, draw.vertexBuffer, indexedBatchVertexView(draw, stride), true);
    frame_calls::setGraphicsRootConstantBufferView(context.commandList, parameter,
        constant.buffer->bufferAddress + static_cast<UINT64>(constant.offset));
    auto& binding = context.graphicsBindings[static_cast<UINT>(batch.constantSlots.front())];
    binding.buffer = constant.buffer;
    binding.offset = constant.offset;
    binding.length = constant.length;
    frame_calls::record(FrameCall::Draws, static_cast<std::uint64_t>(batch.draws.size()));
    return true;
}

void markIndexedDrawTargets(CommandContext* ctx) noexcept {
    if (!ctx->currentPipeline || ctx->currentPipeline->rasterMotionWritesWorldColor) {
        for (size_t index = 0; index < ctx->activeColorTargets.size(); ++index) {
            if (index < ctx->activeColorTargetsTouched.size()) ctx->activeColorTargetsTouched[index] = true;
        }
        if (!ctx->activeColorTargets.empty()) ctx->colorTargetsWritten = true;
    }
}

}

mcdr::Result<void> recordIndexedDrawBatch(CommandContext* context, const IndexedDrawBatch& batch) {
    if (const auto ready = restoreGraphicsState(context, DescriptorBindPoint::GraphicsDeclared); !ready)
        return std::unexpected(ready.error());
    frame_calls::record(FrameCall::PushDescriptors);
    context->storageWritesPending |= context->currentPipeline->writesStorage;
    const auto count = context->currentPipeline->graphicsBindingTypes.size();
    if (const auto bound = bindRegisteredGraphics(context, {batch.firstBindings.data(), count},
                                                   context->graphicsBindingReadScratch); !bound) return bound;

    // The input pass already retained every VB, IB and CBV in the batch until recording retirement.
    const UINT declaredStride = context->currentPipeline->vertexStrides[0];
    const UINT vertexStride = declaredStride ? declaredStride : batch.vertexStride;
    const auto constantCount = batch.constantSlots.size();
    auto* list = context->commandList;
    const auto indirect = recordOrderedIndexedBatch(*context, batch, vertexStride);
    if (!indirect) return std::unexpected(indirect.error());
    if (!*indirect) {
        for (size_t index = 0; index < batch.draws.size(); ++index) {
            const auto& draw = batch.draws[index];
            recordVertexBufferView(context, 0, draw.vertexBuffer, indexedBatchVertexView(draw, vertexStride), true);
            recordIndexBufferView(context, draw.indexBuffer, DXGI_FORMAT_R32_UINT);
            for (size_t constantIndex = 0; constantIndex < constantCount; ++constantIndex) {
                const auto& constant = batch.constants[index * constantCount + constantIndex];
                auto& binding = context->graphicsBindings[static_cast<UINT>(batch.constantSlots[constantIndex])];
                if (binding.buffer != constant.buffer || binding.offset != constant.offset) {
                    frame_calls::setGraphicsRootConstantBufferView(list, batch.constantParameters[constantIndex],
                        constant.buffer->bufferAddress + static_cast<UINT64>(constant.offset));
                }
                binding.buffer = constant.buffer;
                binding.offset = constant.offset;
                binding.length = constant.length;
            }
            frame_calls::record(FrameCall::Draws);
            list->DrawIndexedInstanced(static_cast<UINT>(draw.indexCount), 1, static_cast<UINT>(draw.firstIndex), 0, 0);
        }
    }
    for (size_t index = 0; index < constantCount; ++index) {
        const auto& first = batch.constants[index];
        const auto& last = batch.constants[(batch.draws.size() - 1) * constantCount + index];
        if (first.buffer != last.buffer) {
            invalidateGraphicsBindingReadCache(context);
            break;
        }
    }
    markIndexedDrawTargets(context);
    if (batch.writesDepth) recordDepthAttachmentDraw(context);
    return {};
}

mcdr::Result<void> drawIndexedInstanced(CommandContext* ctx, UINT indexCount, UINT instanceCount,
                                        INT startIndexLocation, INT baseVertexLocation,
                                        UINT startInstanceLocation) {
    if (!ctx || !ctx->listOpen) {
        return mcdr::err("drawIndexedInstanced", "drawIndexed: no open command list");
    }
    if (!ctx->inRenderPass) {
        return mcdr::err("drawIndexedInstanced", "drawIndexed: no open render pass");
    }
    if (const auto ready = ensureGraphicsState(ctx); !ready) return std::unexpected(ready.error());
    if (ctx->currentPipeline->terrainIndexedSignature)
        return mcdr::err("drawIndexedInstanced", "Terrain constants require counted indexed indirect drawing");
    const auto indexBytes = ctx->graphicsIndexView.Format == DXGI_FORMAT_R32_UINT ? 4u : 2u;
    if (!ctx->graphicsIndexBuffer || startIndexLocation < 0 ||
        static_cast<UINT64>(startIndexLocation) + indexCount > ctx->graphicsIndexView.SizeInBytes /
        indexBytes)
        return mcdr::err("drawIndexedInstanced", "index range exceeds the bound buffer");
    markIndexedDrawTargets(ctx);
    frame_calls::record(FrameCall::Draws);
    ctx->commandList->DrawIndexedInstanced(indexCount, instanceCount, static_cast<UINT>(startIndexLocation),
                                           baseVertexLocation, startInstanceLocation);
    if (indexCount != 0 && instanceCount != 0) recordDepthAttachmentDraw(ctx);
    return {};
}

mcdr::Result<void> drawInstanced(CommandContext* ctx, UINT vertexCount, UINT instanceCount, UINT firstVertex,
                                 UINT startInstanceLocation) {
    if (!ctx || !ctx->listOpen) {
        return mcdr::err("drawInstanced", "draw: no open command list");
    }
    if (!ctx->inRenderPass) {
        return mcdr::err("drawInstanced", "draw: no open render pass");
    }
    if (const auto ready = ensureGraphicsState(ctx); !ready) return std::unexpected(ready.error());
    if (ctx->currentPipeline->terrainIndexedSignature)
        return mcdr::err("drawInstanced", "Terrain constants require counted indexed indirect drawing");
    DBG_LOG_DEBUG("draw: vertexCount=%u instance=%u firstVertex=%u", vertexCount, instanceCount, firstVertex);
    frame_calls::record(FrameCall::Draws);
    ctx->commandList->DrawInstanced(vertexCount, instanceCount, firstVertex, startInstanceLocation);
    if (vertexCount != 0 && instanceCount != 0) recordDepthAttachmentDraw(ctx);
    return {};
}

mcdr::Result<void> drawIndexedIndirect(CommandContext* ctx, Dx12Object* commands, long long offset,
                                       UINT drawCount) {
    if (!ctx || !ctx->listOpen) {
        return mcdr::err("drawIndexedIndirect", "drawIndexedIndirect: no open command list");
    }
    if (!ctx->inRenderPass) {
        return mcdr::err("drawIndexedIndirect", "drawIndexedIndirect: no open render pass");
    }
    if (!commands || commands->kind != Dx12Object::Kind::Buffer || !commands->resource ||
        offset < 0 || offset % 4 != 0 || offset > commands->size ||
        drawCount > static_cast<UINT64>(commands->size - offset) / sizeof(D3D12_DRAW_INDEXED_ARGUMENTS)) {
        return mcdr::err("drawIndexedIndirect", "indirect command range is invalid");
    }
    if (const auto ready = ensureGraphicsState(ctx); !ready) return std::unexpected(ready.error());
    if (ctx->currentPipeline->terrainIndexedSignature)
        return mcdr::err("drawIndexedIndirect", "Terrain constants require counted indexed indirect drawing");
    if (!gCtx.cmdSigIndexed) {
        return mcdr::err("drawIndexedIndirect", "drawIndexedIndirect: no indexed command signature");
    }
    frame_calls::executeIndirect(ctx->commandList, gCtx.cmdSigIndexed.Get(), drawCount, commands->resource.Get(),
                                      static_cast<UINT64>(offset), nullptr, 0);
    if (drawCount != 0) recordDepthAttachmentDraw(ctx);
    return {};
}

mcdr::Result<void> drawTerrainIndirect(CommandContext* ctx, Dx12Object* commands, int64_t offset,
                                      int64_t countOffset, UINT maxCount) {
    constexpr auto operation = "drawTerrainIndirect";
    constexpr int64_t countBytes = sizeof(UINT);
    if (!ctx || !ctx->listOpen || !ctx->inRenderPass || !ctx->currentPipeline || ctx->currentPipeline->isMesh ||
        !ctx->graphicsIndexBuffer)
        return mcdr::err(operation, "Terrain indirect drawing requires an indexed raster pass");

    if (!commands || commands->kind != Dx12Object::Kind::Buffer || !commands->resource ||
        commands->heapType != D3D12_HEAP_TYPE_DEFAULT || !(commands->usage & kBufferUavUsage) ||
        offset < 0 || offset % countBytes != 0 || offset > commands->size ||
        countOffset < 0 || countOffset % countBytes != 0 || countOffset > commands->size ||
        commands->size - countOffset < countBytes)
        return mcdr::err(operation, "Invalid terrain indirect buffer or offsets");

    const auto& terrainSignature = ctx->currentPipeline->terrainIndexedSignature;
    const auto stride = terrainSignature ? kTerrainIndexedArgumentBytes : kIndexedArgumentBytes;
    const auto bytes = static_cast<int64_t>(maxCount) * static_cast<int64_t>(stride);
    if (bytes > commands->size - offset ||
        (countOffset < offset + bytes && offset < countOffset + countBytes))
        return mcdr::err(operation, "Terrain indirect commands exceed the buffer or overlap the count");
    auto* signature = terrainSignature ? terrainSignature.Get() : gCtx.cmdSigIndexed.Get();
    if (!signature) return mcdr::err(operation, "Indexed command signature is unavailable");
    if (const auto ready = ensureGraphicsState(ctx); !ready) return std::unexpected(ready.error());
    auto* arguments = commands->resource.Get();
    markIndexedDrawTargets(ctx);
    frame_calls::executeIndirect(ctx->commandList, signature, maxCount, arguments, static_cast<UINT64>(offset),
                                      arguments, static_cast<UINT64>(countOffset));
    // Only the GPU knows whether the count was zero.
    recordDepthAttachmentDraw(ctx);
    return {};
}

mcdr::Result<void> drawIndirect(CommandContext* ctx, Dx12Object* commands, long long offset, UINT drawCount) {
    if (!ctx || !ctx->listOpen) {
        return mcdr::err("drawIndirect", "drawIndirect: no open command list");
    }
    if (!ctx->inRenderPass) {
        return mcdr::err("drawIndirect", "drawIndirect: no open render pass");
    }
    if (!commands || commands->kind != Dx12Object::Kind::Buffer || !commands->resource ||
        offset < 0 || offset % 4 != 0 || offset > commands->size ||
        drawCount > static_cast<UINT64>(commands->size - offset) / sizeof(D3D12_DRAW_ARGUMENTS)) {
        return mcdr::err("drawIndirect", "indirect command range is invalid");
    }
    if (const auto ready = ensureGraphicsState(ctx); !ready) return std::unexpected(ready.error());
    if (ctx->currentPipeline->terrainIndexedSignature)
        return mcdr::err("drawIndirect", "Terrain constants require counted indexed indirect drawing");
    if (!gCtx.cmdSigNonIndexed) {
        return mcdr::err("drawIndirect", "drawIndirect: no non-indexed command signature");
    }
    frame_calls::executeIndirect(ctx->commandList, gCtx.cmdSigNonIndexed.Get(), drawCount, commands->resource.Get(),
                                      static_cast<UINT64>(offset), nullptr, 0);
    if (drawCount != 0) recordDepthAttachmentDraw(ctx);
    return {};
}

void dbgReadbackTexturePixels(Dx12Object* tex, const char* tag) {
    if (gAsyncRenderCtx != nullptr) return;
    if (!tex || tex->kind != Dx12Object::Kind::Texture || !tex->resource) return;
    if (auto idle = deviceWaitIdle(); !idle) return;
    ID3D12Resource* r = tex->resource.Get();
    D3D12_RESOURCE_DESC td = r->GetDesc();
    UINT w = static_cast<UINT>(td.Width), h = td.Height;
    if (w == 0 || h == 0 || w > 16384 || h > 16384) return;

    DXGI_FORMAT fmt = td.Format;
    UINT bpp = 4;
    DXGI_FORMAT fbFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    switch (fmt) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UINT:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_SNORM:
        case DXGI_FORMAT_R8G8B8A8_SINT: bpp = 4;
            fbFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
            break;
        case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R16G16B16A16_SNORM:
        case DXGI_FORMAT_R16G16B16A16_UINT:
        case DXGI_FORMAT_R16G16B16A16_SINT:
        case DXGI_FORMAT_R16G16B16A16_FLOAT: bpp = 8;
            fbFmt = DXGI_FORMAT_R16G16B16A16_UNORM;
            break;
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_UINT:
        case DXGI_FORMAT_R32G32B32A32_SINT: bpp = 16;
            fbFmt = DXGI_FORMAT_R32G32_FLOAT;
            break;
        case DXGI_FORMAT_R8_UNORM:
        case DXGI_FORMAT_R8_UINT:
        case DXGI_FORMAT_R8_SNORM:
        case DXGI_FORMAT_R8_SINT: bpp = 1;
            fbFmt = DXGI_FORMAT_R8_UNORM;
            break;
        default: bpp = 4;
            fbFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
            break;
    }
    fbFmt = fmt;
    UINT64 rowBytes = static_cast<UINT64>(w) * bpp;
    UINT64 pitch = (rowBytes + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1)
                   & ~static_cast<UINT64>(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
    UINT64 total = pitch * h;

    auto& [staging, alloc, cl] = gCtx.debugTextureReadback;
    if (!staging || staging->GetDesc().Width < total) {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = total;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        hp.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
        hp.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
        hp.CreationNodeMask = 0;
        hp.VisibleNodeMask = 0;
        if (FAILED(
            d3d12_mc::frame_calls::createCommittedResource(gCtx.device, &hp, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                IID_PPV_ARGS(&staging))))
            return;
    }
    if (!alloc
        && FAILED(gCtx.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))))
        return;
    if (!cl) {
        if (FAILED(gCtx.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
            IID_PPV_ARGS(&cl))))
            return;
    } else {
        alloc->Reset();
        cl->Reset(alloc.Get(), nullptr);
    }
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    frame_calls::resourceBarrier(cl, 1, &b);

    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = r;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = staging.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Offset = 0;
    dst.PlacedFootprint.Footprint.Format = fbFmt;
    dst.PlacedFootprint.Footprint.Width = w;
    dst.PlacedFootprint.Footprint.Height = h;
    dst.PlacedFootprint.Footprint.Depth = 1;
    dst.PlacedFootprint.Footprint.RowPitch = static_cast<UINT>(pitch);
    cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);

    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    frame_calls::resourceBarrier(cl, 1, &b);
    cl->Close();

    ID3D12CommandList* lists[] = {cl.Get()};
    frame_calls::executeCommandLists(gCtx.queue, 1, lists);
    UINT64 fv = ++gCtx.queueFenceValue;
    if (FAILED(gCtx.queue->Signal(gCtx.queueFence.Get(), fv))) return;
    if (auto waited = waitForQueueFenceValue(fv, 5'000'000'000ULL); !waited) return;

    void* ptr = nullptr;
    if (FAILED(staging->Map(0, nullptr, &ptr))) {
        const HRESULT rr = gCtx.device ? gCtx.device->GetDeviceRemovedReason() : E_FAIL;
        dbgLogError(
            "readback[%s]: staging Map failed (fmt=%d %ux%u pitch=%llu total=%llu removedReason=0x%08X)",
            tag, static_cast<int>(fmt), w, h, static_cast<unsigned long long>(pitch),
            static_cast<unsigned long long>(total), static_cast<unsigned>(rr));
        return;
    }
    auto base = static_cast<const uint8_t*>(ptr);
    int xs[3] = {0, static_cast<int>(w) / 2, static_cast<int>(w) - 1};
    int ys[3] = {0, static_cast<int>(h) / 2, static_cast<int>(h) - 1};
    for (int yi = 0; yi < 3; ++yi) {
        for (int xi = 0; xi < 3; ++xi) {
            const uint8_t* p = base + static_cast<UINT64>(ys[yi]) * pitch + static_cast<UINT64>(xs[xi]) * bpp;
            dbgLogDebug("rbTex[%s][%ux%u] (%d,%d) = RGBA(%3d,%3d,%3d,%3d)", tag, w, h, xs[xi], ys[yi], p[0],
                        p[1],
                        p[2], p[3]);
        }
    }
    if (nativeLogLevel() >= 3) dbgDumpPixelsToFile(base, w, h, pitch, tag);
    staging->Unmap(0, nullptr);
}

void dbgDumpPixelsToFile(const uint8_t* rgba, UINT w, UINT h, UINT64 pitch, const char* tag) {
    if (!rgba || w == 0 || h == 0 || w > 16384 || h > 16384) return;

    {
        char path[256];
        snprintf(path, sizeof(path), "dx12_dump_%s.bmp", tag);
        FILE* f = fopen(path, "wb");
        if (f) {
            UINT64 rowBytes = static_cast<UINT64>(w) * 4;
            UINT64 padded = (rowBytes + 3) & ~3ULL;
            UINT64 imgSize = padded * h;
            uint32_t bfSize = static_cast<uint32_t>(54 + imgSize);
            uint8_t hdr[54] = {0};
            hdr[0] = 'B';
            hdr[1] = 'M';
            hdr[2] = static_cast<uint8_t>(bfSize & 0xFF);
            hdr[3] = static_cast<uint8_t>((bfSize >> 8) & 0xFF);
            hdr[4] = static_cast<uint8_t>((bfSize >> 16) & 0xFF);
            hdr[5] = static_cast<uint8_t>((bfSize >> 24) & 0xFF);
            hdr[10] = 54;
            hdr[14] = 40;
            hdr[18] = static_cast<uint8_t>(w & 0xFF);
            hdr[19] = static_cast<uint8_t>((w >> 8) & 0xFF);
            hdr[20] = static_cast<uint8_t>((w >> 16) & 0xFF);
            hdr[21] = static_cast<uint8_t>((w >> 24) & 0xFF);
            uint32_t hh = h;
            hdr[22] = static_cast<uint8_t>(hh & 0xFF);
            hdr[23] = static_cast<uint8_t>((hh >> 8) & 0xFF);
            hdr[24] = static_cast<uint8_t>((hh >> 16) & 0xFF);
            hdr[25] = static_cast<uint8_t>((hh >> 24) & 0xFF);
            hdr[26] = 1;
            hdr[28] = 32;
            hdr[34] = static_cast<uint8_t>(imgSize & 0xFF);
            hdr[35] = static_cast<uint8_t>((imgSize >> 8) & 0xFF);
            hdr[36] = static_cast<uint8_t>((imgSize >> 16) & 0xFF);
            hdr[37] = static_cast<uint8_t>((imgSize >> 24) & 0xFF);
            fwrite(hdr, 1, 54, f);
            for (UINT y = h; y > 0; --y) {
                const uint8_t* row = rgba + static_cast<UINT64>(y - 1) * pitch;
                for (UINT x = 0; x < w; ++x) {
                    uint8_t bgr[4];
                    bgr[0] = row[x * 4 + 2];
                    bgr[1] = row[x * 4 + 1];
                    bgr[2] = row[x * 4 + 0];
                    bgr[3] = row[x * 4 + 3];
                    fwrite(bgr, 1, 4, f);
                }
            }
            fclose(f);
            dbgLogDebug("dump[%s] BMP saved %ux%u -> %s (rgba=%p)", tag, w, h, path,
                        reinterpret_cast<const void*>(rgba));
        } else {
            dbgLogDebug("dump[%s] BMP open failed (%s)", tag, path);
        }
    }

    constexpr int cols = 96;
    auto lumaChars = " .:-=+*#%@";
    int rows = static_cast<int>(static_cast<UINT64>(h) * cols / w);
    if (rows < 1) rows = 1;
    if (rows > 64) rows = 64;
    std::string art;
    art.reserve(static_cast<size_t>(cols) * rows + rows);
    for (int ry = 0; ry < rows; ++ry) {
        UINT y0 = static_cast<UINT>(static_cast<UINT64>(ry) * h / rows);
        UINT y1 = static_cast<UINT>(static_cast<UINT64>(ry + 1) * h / rows);
        if (y1 <= y0) y1 = y0 + 1;
        if (y1 > h) y1 = h;
        for (int rx = 0; rx < cols; ++rx) {
            UINT x0 = static_cast<UINT>(static_cast<UINT64>(rx) * w / cols);
            UINT x1 = static_cast<UINT>(static_cast<UINT64>(rx + 1) * w / cols);
            if (x1 <= x0) x1 = x0 + 1;
            if (x1 > w) x1 = w;
            unsigned r = 0, g = 0, b = 0, a = 0;
            UINT cnt = 0;
            for (UINT y = y0; y < y1; ++y) {
                const uint8_t* row = rgba + static_cast<UINT64>(y) * pitch;
                for (UINT x = x0; x < x1; ++x) {
                    r += row[x * 4 + 0];
                    g += row[x * 4 + 1];
                    b += row[x * 4 + 2];
                    a += row[x * 4 + 3];
                    ++cnt;
                }
            }
            if (cnt == 0) {
                art += ' ';
                continue;
            }
            r /= cnt;
            g /= cnt;
            b /= cnt;
            a /= cnt;
            int mx = static_cast<int>(r);
            int mn = mx;
            mx = std::max({mx, static_cast<int>(g), static_cast<int>(b)});
            mn = std::min({mn, static_cast<int>(g), static_cast<int>(b)});
            const int luma = static_cast<int>((r * 299u + g * 587u + b * 114u) / 1000u);
            int sat = (mx == 0) ? 0 : (mx - mn) * 255 / mx;
            if (sat > 90 && luma > 40) {
                char hue = '?';
                if (r > g && r > b)
                    hue = 'R';
                else if (g > r && g > b)
                    hue = 'G';
                else if (b > r && b > g)
                    hue = 'B';
                else if (r > 120 && g > 120 && b < 90)
                    hue = 'Y';
                else if (r > 120 && b > 120 && g < 90)
                    hue = 'M';
                else if (g > 120 && b > 120 && r < 90)
                    hue = 'C';
                else if (r > 180 && g > 180 && b > 180)
                    hue = 'W';
                art += hue;
            } else {
                int idx = luma * 9 / 255;
                if (idx > 9) idx = 9;
                art += lumaChars[idx];
            }
        }
        art += '\n';
    }
    dbgLogDebug("dump[%s] ASCII %dx%d (grid %dx%d):\n%s", tag, w, h, cols, rows, art.c_str());
}

void dbgReadbackBufferBytes(Dx12Object* buf, long long offset, int len, const char* tag) {
    if (gAsyncRenderCtx != nullptr) return;
    if (!buf || buf->kind != Dx12Object::Kind::Buffer || !buf->resource) return;
    if (offset < 0 || offset >= buf->size) return;
    long long avail = buf->size - offset;
    if (len <= 0) len = static_cast<int>(std::min(avail, 128LL));
    len = static_cast<int>(std::min(static_cast<long long>(len), avail));
    if (len <= 0) return;

    void* ptr = nullptr;
    ID3D12Resource* unmapRes = nullptr;
    if (buf->heapType == D3D12_HEAP_TYPE_UPLOAD) {
        D3D12_RANGE range{static_cast<SIZE_T>(offset), static_cast<SIZE_T>(offset + len)};
        if (FAILED(buf->resource->Map(0, &range, &ptr))) return;
        unmapRes = buf->resource.Get();
    } else {
        if (auto idle = deviceWaitIdle(); !idle) return;
        UINT64 total = (static_cast<UINT64>(len) + 255) & ~255ULL;
        auto& [staging, alloc, cl] = gCtx.debugBufferReadback;
        if (!staging || staging->GetDesc().Width < total) {
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Width = total;
            desc.Height = 1;
            desc.DepthOrArraySize = 1;
            desc.MipLevels = 1;
            desc.SampleDesc.Count = 1;
            desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            desc.Flags = D3D12_RESOURCE_FLAG_NONE;
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_READBACK;
            hp.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
            hp.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
            hp.CreationNodeMask = 0;
            hp.VisibleNodeMask = 0;
            if (FAILED(
                d3d12_mc::frame_calls::createCommittedResource(gCtx.device, &hp, D3D12_HEAP_FLAG_NONE, &desc,
                    D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                    IID_PPV_ARGS(&staging))))
                return;
        }
        if (!alloc
            && FAILED(
                gCtx.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))))
            return;
        if (!cl) {
            if (FAILED(gCtx.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                IID_PPV_ARGS(&cl))))
                return;
        } else {
            alloc->Reset();
            cl->Reset(alloc.Get(), nullptr);
        }
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = buf->resource.Get();
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        if (!isUploadHeap(buf->heapType)) frame_calls::resourceBarrier(cl, 1, &b);
        cl->CopyBufferRegion(staging.Get(), 0, buf->resource.Get(), static_cast<UINT64>(offset),
                             static_cast<UINT64>(len));
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
        if (!isUploadHeap(buf->heapType)) frame_calls::resourceBarrier(cl, 1, &b);
        cl->Close();

        ID3D12CommandList* lists[] = {cl.Get()};
        frame_calls::executeCommandLists(gCtx.queue, 1, lists);
        UINT64 fv = ++gCtx.queueFenceValue;
        if (FAILED(gCtx.queue->Signal(gCtx.queueFence.Get(), fv))) return;
        if (auto waited = waitForQueueFenceValue(fv, 5'000'000'000ULL); !waited) return;
        if (FAILED(staging->Map(0, nullptr, &ptr))) return;
        unmapRes = staging.Get();
    }

    auto f = static_cast<const float*>(ptr);
    auto b8 = static_cast<const uint8_t*>(ptr);
    std::string fs;
    int nf = std::min(len / 4, 12);
    for (int i = 0; i < nf; ++i) {
        char t[32];
        snprintf(t, sizeof(t), "%g ", static_cast<double>(f[i]));
        fs += t;
    }
    std::string hs;
    int nh = std::min(len, 16);
    for (int i = 0; i < nh; ++i) {
        char t[8];
        snprintf(t, sizeof(t), "%02X ", b8[i]);
        hs += t;
    }
    dbgLogDebug("rbBuf[%s] off=%lld len=%d heap=%d floats=[%s] hex=[%s]", tag, offset, len,
                static_cast<int>(buf->heapType), fs.c_str(), hs.c_str());
    unmapRes->Unmap(0, nullptr);
}

static std::string wideToUtf8(const wchar_t* w) {
    if (w == nullptr || w[0] == L'\0') {
        return std::string();
    }
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) {
        return std::string();
    }
    std::string s(static_cast<size_t>(n), '\0');
    const int written = WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    if (written <= 1) {
        return std::string();
    }
    s.resize(static_cast<size_t>(written - 1));
    return s;
}

std::string enumerateAdaptersJson() {
    loadPixCapturer();
    nlohmann::json list = nlohmann::json::array();
    {
        ComPtr<IDXGIFactory4> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
            return "[{\"error\":\"CreateDXGIFactory1 failed\"}]";
        }
        for (UINT i = 0;; ++i) {
            ComPtr<IDXGIAdapter> adapter;
            if (FAILED(factory->EnumAdapters(i, &adapter))) break;
            DXGI_ADAPTER_DESC desc{};
            if (FAILED(adapter->GetDesc(&desc))) continue;
            const D3D_FEATURE_LEVEL highest = probeHighestFeatureLevel(adapter.Get());
            if (highest < D3D_FEATURE_LEVEL_12_0) continue;
            char luidBuf[32] = {};
            snprintf(luidBuf, sizeof(luidBuf), "%08X%08X",
                     static_cast<unsigned>(desc.AdapterLuid.LowPart),
                     static_cast<unsigned>(desc.AdapterLuid.HighPart));
            char vidBuf[16] = {};
            snprintf(vidBuf, sizeof(vidBuf), "0x%08X", desc.VendorId);
            char didBuf[16] = {};
            snprintf(didBuf, sizeof(didBuf), "0x%08X", desc.DeviceId);
            list.push_back(nlohmann::json{
                {"name", wideToUtf8(desc.Description)},
                {"luid", luidBuf},
                {"vid", vidBuf},
                {"did", didBuf},
                {"feature_level", featureLevelName(highest)},
                {"feature_level_value", static_cast<int>(highest)},
                {"vram_gb", static_cast<long long>(desc.DedicatedVideoMemory / (1024LL * 1024 * 1024))},
            });
        }
    }
    return list.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

namespace {

struct DxCoreInfo {
    bool ok = false;
    bool isHardware = false;
    bool isIntegrated = false;
    bool isDetachable = false;
    std::string driverVersion;
    std::string driverDescription;
};

}

static void readDxCoreBool(IDXCoreAdapter* adapter, DXCoreAdapterProperty prop, bool& out) {
    if (!adapter->IsPropertySupported(prop)) {
        return;
    }
    bool value = false;
    if (SUCCEEDED(adapter->GetProperty(prop, sizeof(value), &value))) {
        out = value;
    }
}

static void queryDxCoreInfo(const LUID& luid, DxCoreInfo& out) {
    static HMODULE sDxCore = LoadLibraryW(L"dxcore.dll");
    if (sDxCore == nullptr) {
        return;
    }

    using PfnCreateAdapterFactory = HRESULT(WINAPI*)(REFIID, void**);
    static auto sCreate =
        reinterpret_cast<PfnCreateAdapterFactory>(GetProcAddress(sDxCore, "DXCoreCreateAdapterFactory"));
    if (sCreate == nullptr) {
        return;
    }

    ComPtr<IDXCoreAdapterFactory> factory;
    if (FAILED(sCreate(__uuidof(IDXCoreAdapterFactory), reinterpret_cast<void**>(factory.GetAddressOf())))) {
        return;
    }

    ComPtr<IDXCoreAdapter> adapter;
    if (FAILED(factory->GetAdapterByLuid(luid, __uuidof(IDXCoreAdapter),
        reinterpret_cast<void**>(adapter.GetAddressOf())))) {
        return;
    }

    out.ok = true;

    if (adapter->IsPropertySupported(DXCoreAdapterProperty::DriverVersion)) {
        uint64_t raw = 0;
        if (SUCCEEDED(adapter->GetProperty(DXCoreAdapterProperty::DriverVersion, sizeof(raw), &raw))) {
            const unsigned vA = static_cast<unsigned>((raw >> 48) & 0xFFFFu);
            const unsigned vB = static_cast<unsigned>((raw >> 32) & 0xFFFFu);
            const unsigned vC = static_cast<unsigned>((raw >> 16) & 0xFFFFu);
            const unsigned vD = static_cast<unsigned>(raw & 0xFFFFu);
            char buf[64] = {};
            snprintf(buf, sizeof(buf), "%u.%u.%u.%u", vA, vB, vC, vD);
            out.driverVersion = buf;
        }
    }

    if (adapter->IsPropertySupported(DXCoreAdapterProperty::DriverDescription)) {
        size_t need = 0;
        if (SUCCEEDED(adapter->GetPropertySize(DXCoreAdapterProperty::DriverDescription, &need))
            && need > 0) {
            std::vector<char> text(need + 1, '\0');
            if (SUCCEEDED(
                adapter->GetProperty(DXCoreAdapterProperty::DriverDescription, need, text.data()))) {
                text.back() = '\0';
                out.driverDescription = text.data();
            }
        }
    }

    readDxCoreBool(adapter.Get(), DXCoreAdapterProperty::IsHardware, out.isHardware);
    readDxCoreBool(adapter.Get(), DXCoreAdapterProperty::IsIntegrated, out.isIntegrated);
    readDxCoreBool(adapter.Get(), DXCoreAdapterProperty::IsDetachable, out.isDetachable);
}

std::string adapterInfoJson() {
    if (!gCtx.device) {
        return std::string();
    }

    const LUID luid = gCtx.device->GetAdapterLuid();

    DXGI_ADAPTER_DESC desc{};
    UINT descFlags = 0;
    bool haveDesc = false;
    bool haveFlags = false;
    {
        ComPtr<IDXGIFactory4> factory;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
            ComPtr<IDXGIAdapter> adapter;
            if (SUCCEEDED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter)))) {
                ComPtr<IDXGIAdapter1> adapter1;
                DXGI_ADAPTER_DESC1 desc1{};
                if (SUCCEEDED(adapter.As(&adapter1)) && SUCCEEDED(adapter1->GetDesc1(&desc1))) {
                    std::memcpy(&desc, &desc1, sizeof(desc));
                    descFlags = desc1.Flags;
                    haveFlags = true;
                    haveDesc = true;
                } else if (SUCCEEDED(adapter->GetDesc(&desc))) {
                    haveDesc = true;
                }
            }
        }
    }

    DxCoreInfo core;
    queryDxCoreInfo(luid, core);

    std::string name;
    if (haveDesc) {
        name = wideToUtf8(desc.Description);
    }
    if (name.empty()) {
        name = gCtx.adapterName;
    }

    const UINT vendorId = haveDesc ? desc.VendorId : 0u;
    const UINT deviceId = haveDesc ? desc.DeviceId : 0u;
    const UINT subsysId = haveDesc ? desc.SubSysId : 0u;
    const UINT revision = haveDesc ? desc.Revision : 0u;

    std::string vendor;
    char vendorFallback[32] = {};
    snprintf(vendorFallback, sizeof(vendorFallback), "0x%x", vendorId);
    switch (vendorId) {
        case 4098:
        case 4130: vendor = "AMD";
            break;
        case 4318:
        case 4818: vendor = "NVIDIA";
            break;
        case 32902: vendor = "INTEL";
            break;
        case 5772:
        case 6091:
        case 6505:
        case 20803: vendor = "QUALCOMM";
            break;
        case 4112: vendor = "IMGTEC";
            break;
        case 5348: vendor = "BROADCOM";
            break;
        case 5045: vendor = "ARM";
            break;
        case 5140: vendor = "MICROSOFT";
            break;
        case 4203: vendor = "APPLE";
            break;
        default: vendor = vendorFallback;
            break;
    }

    const char* featureLevel = featureLevelName(gCtx.featureLevel);

    std::string deviceType;
    if (core.ok) {
        if (!core.isHardware) {
            deviceType = "cpu";
        } else if (core.isIntegrated) {
            deviceType = "integrated";
        } else if (core.isDetachable) {
            deviceType = "virtual";
        } else {
            deviceType = "discrete";
        }
    } else if (haveFlags && (descFlags & static_cast<UINT>(DXGI_ADAPTER_FLAG_SOFTWARE)) != 0u) {
        deviceType = "cpu";
    } else {
        deviceType = "discrete";
    }

    char luidBuf[32] = {};
    snprintf(luidBuf, sizeof(luidBuf), "%08X%08X", static_cast<unsigned>(luid.LowPart),
             static_cast<unsigned>(luid.HighPart));

    nlohmann::json j;
    j["name"] = name;
    j["vendor"] = vendor;
    j["vendor_id"] = vendorId;
    j["device_id"] = deviceId;
    j["subsys_id"] = subsysId;
    j["revision"] = revision;
    j["feature_level"] = featureLevel;
    j["feature_level_value"] = gCtx.featureLevel;
    j["driver_version"] = core.driverVersion;
    j["driver_description"] = core.driverDescription;
    j["device_type"] = deviceType;
    j["vram_bytes"] = haveDesc ? desc.DedicatedVideoMemory : 0;
    j["shared_bytes"] = haveDesc ? desc.SharedSystemMemory : 0;
    j["dedicated_system_bytes"] =
        haveDesc ? desc.DedicatedSystemMemory : 0;
    j["luid"] = luidBuf;
    j["is_hardware"] = core.isHardware;
    j["is_detachable"] = core.isDetachable;
    j["dxcore"] = core.ok;
    std::string body = j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    appendJsonFields(body, capabilitiesJson(gCtx.caps));
    return body;
}

int setDlssEnabled(int enabled) {
    const bool want = enabled != 0;
    if (want == gCtx.dlssEnabled) {
        return want ? 1 : 0;
    }
    gCtx.dlssEnabled = want;
    dbgLogInfo("DLSS %s (independent of anti-aliasing; aaMode=%d)",
               want ? "enabled" : "disabled", gCtx.aaMode);
    if (want) {
        dbgLogInfo("DLSS gate is now open; the next world frame will try to create/evaluate");
    }
    return want ? 1 : 0;
}

thread_local std::string gDlssLastFailure;

bool dlssIsEnabled() {
    return gCtx.dlssEnabled;
}

std::string dlssLastFailureText() {
    return gDlssLastFailure;
}

void setDlssFailure(const char* stage, int32_t result) {
    char note[512] = {};
    mcdr_dlss_query(note, sizeof(note), nullptr, 0, nullptr, 0, nullptr);
    gDlssLastFailure = std::string("DLSS ") + stage;
    if (result != 0) {
        gDlssLastFailure += " rc=" + std::to_string(result);
    }
    if (note[0] != '\0') {
        gDlssLastFailure += ": ";
        gDlssLastFailure += note;
    }
}

namespace {
int32_t createDlssTexture(CommandContext* ctx, const DlssTextureDesc* desc, void** outObject,
                          void** outResource) {
    if (outObject != nullptr) *outObject = nullptr;
    if (outResource != nullptr) *outResource = nullptr;
    if (desc == nullptr || outObject == nullptr || outResource == nullptr) {
        return 0;
    }
    if (gCtx.device == nullptr || desc->dxgiFormat == 0 || desc->width == 0 ||
        desc->height == 0) {
        return 0;
    }
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rdesc{};
    rdesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rdesc.Width = desc->width;
    rdesc.Height = desc->height;
    rdesc.DepthOrArraySize = static_cast<UINT16>((desc->arraySize > 1) ? desc->arraySize : 1);
    rdesc.MipLevels = static_cast<UINT16>((desc->mipLevels > 1) ? desc->mipLevels : 1);
    rdesc.Format = static_cast<DXGI_FORMAT>(desc->dxgiFormat);
    rdesc.SampleDesc.Count = (desc->sampleCount > 0) ? desc->sampleCount : 1;
    rdesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rdesc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(desc->flags);
    auto obj = std::make_unique<Dx12Object>();
    obj->kind = Dx12Object::Kind::Texture;
    obj->heapType = D3D12_HEAP_TYPE_DEFAULT;
    obj->dxgiFormat = rdesc.Format;
    obj->size = static_cast<long long>(desc->width) * desc->height;
    const HRESULT hr = frame_calls::createCommittedResource(gCtx.device,
                                                            &heap, D3D12_HEAP_FLAG_NONE, &rdesc,
                                                            D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                            IID_PPV_ARGS(&obj->resource));
    if (FAILED(hr)) {
        dbgLogWarn("B4: DLSS private texture creation failed (%ux%u fmt=%d flags=0x%X): %s",
                   desc->width, desc->height, static_cast<int>(rdesc.Format),
                   static_cast<unsigned>(desc->flags), formatBackendResult(hr).c_str());
        return -1;
    }
    const auto layout = describeTexture(obj->resource->GetDesc());
    if (!layout) {
        dbgLogWarn("%s", layout.error().message.c_str());
        return -1;
    }
    obj->textureLayout = *layout;
    Dx12Object* raw = obj.release();
    if (ctx != nullptr) {
        ctx->resourceState[raw->resource.Get()] = D3D12_RESOURCE_STATE_COMMON;
    }
    *outObject = static_cast<void*>(raw);
    *outResource = static_cast<void*>(raw->resource.Get());
    dbgLogInfo("B4: module created a private DLSS texture: %ux%u fmt=%d mips=%u array=%u samples=%u "
               "flags=0x%X handle=%p resource=%p; registered in the tracked state map (COMMON, ctx=%p)",
               desc->width, desc->height, static_cast<int>(rdesc.Format),
               static_cast<unsigned>(rdesc.MipLevels), static_cast<unsigned>(rdesc.DepthOrArraySize),
               static_cast<unsigned>(rdesc.SampleDesc.Count), static_cast<unsigned>(desc->flags),
               static_cast<void*>(raw), static_cast<void*>(raw->resource.Get()),
               static_cast<void*>(ctx));
    return 1;
}

void destroyDlssTexture(CommandContext* ctx, void* object) {
    auto* obj = static_cast<Dx12Object*>(object);
    if (obj == nullptr) {
        return;
    }
    if (ctx != nullptr && obj->resource) {
        ctx->resourceState.erase(obj->resource.Get());
        ctx->subresourceState.erase(obj->resource.Get());
    }
    dbgLogInfo("B4: module destroys a private DLSS texture: handle=%p resource=%p", object,
               obj->resource ? static_cast<void*>(obj->resource.Get()) : nullptr);
    destroyObject(obj);
}
}

int applyDlssToTexture(CommandContext* ctx, const mcdr_dlss_input& in) {
    gDlssLastFailure.clear();
    auto reject = [](const char* reason, int32_t result = 0) {
        setDlssFailure(reason, result);
        return -1;
    };
    if (!ctx || !ctx->listOpen || ctx->commandList == nullptr) {
        return reject("rejected: command list is not open");
    }
    if (in.pInColor == nullptr || in.pInDepth == nullptr || in.pInMotionVectors == nullptr ||
        in.pInOutput == nullptr) {
        return reject("rejected: missing input texture");
    }
    if (in.renderWidth <= 0 || in.renderHeight <= 0 || in.targetWidth <= 0 || in.targetHeight <= 0) {
        return reject("rejected: non-positive render or target dimensions");
    }
    wireDlssImpl();
    retainObjectForRecording(ctx, in.pInColor);
    retainObjectForRecording(ctx, in.pInDepth);
    retainObjectForRecording(ctx, in.pInMotionVectors);
    retainObjectForRecording(ctx, in.pInOutput);
    if (in.pInExposure) {
        auto* exposure = reinterpret_cast<Dx12Object*>(in.pInExposure);
        if (exposure->kind != Dx12Object::Kind::Texture || !exposure->resource ||
            exposure->dxgiFormat != DXGI_FORMAT_R32_FLOAT || exposure->resource->GetDesc().Width != 1 ||
            exposure->resource->GetDesc().Height != 1)
            return reject("rejected: incompatible exposure texture");
        retainObjectForRecording(ctx, in.pInExposure);
    }
    auto unwrapResource = [](mcdr_object* handle) -> void* {
        auto* obj = handle;
        return obj != nullptr ? reinterpret_cast<void*>(obj->resource.Get()) : nullptr;
    };
    mcdr_dlss_input resolved = in;
    resolved.pInColor = reinterpret_cast<mcdr_object*>(unwrapResource(in.pInColor));
    resolved.pInDepth = reinterpret_cast<mcdr_object*>(unwrapResource(in.pInDepth));
    resolved.pInMotionVectors = reinterpret_cast<mcdr_object*>(unwrapResource(in.pInMotionVectors));
    resolved.pInOutput = reinterpret_cast<mcdr_object*>(unwrapResource(in.pInOutput));
    resolved.pInExposure = reinterpret_cast<mcdr_object*>(unwrapResource(in.pInExposure));
    if (resolved.pInColor == nullptr || resolved.pInDepth == nullptr || resolved.pInOutput == nullptr) {
        static bool s_loggedMissing = false;
        if (!s_loggedMissing) {
            s_loggedMissing = true;
            dbgLogWarn("DLSS skipped — color/depth/output did not unwrap to a D3D12 resource "
                       "(color=%p depth=%p out=%p); the data plane handed over a handle that is not "
                       "a live texture",
                       resolved.pInColor, resolved.pInDepth, resolved.pInOutput);
        }
        return reject("rejected: input texture did not unwrap to a resource");
    }
    if (resolved.pInMotionVectors == nullptr) {
        static bool s_loggedNoMv = false;
        if (!s_loggedNoMv) {
            s_loggedNoMv = true;
            dbgLogWarn("DLSS skipped — no motion-vector texture this frame (the velocity pass "
                "is off or did not record); DLSS needs per-pixel motion vectors, so it stays "
                "off until one exists. Enable it with -Pdxrmc.temporal.velocity=true.");
        }
        return reject("rejected: motion-vector texture did not unwrap to a resource");
    }
    if (mcdr_dlss_can_run(gCtx.device.Get()) != 1) {
        return reject("initialization unavailable");
    }
    DlssTransitionFn tl = [](void* opaqueCtx, void* resource, int32_t toState) noexcept {
        auto* c = static_cast<CommandContext*>(opaqueCtx);
        if (c == nullptr || resource == nullptr) {
            return;
        }
        transitionTo(c, static_cast<ID3D12Resource*>(resource), D3D12_RESOURCE_STATE_COMMON,
                     static_cast<D3D12_RESOURCE_STATES>(toState));
    };
    const auto outputFlags = static_cast<ID3D12Resource*>(
        reinterpret_cast<void*>(resolved.pInOutput))->GetDesc().Flags;
    if ((outputFlags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0) {
        void* overrideRaw = nullptr;
        if (gCtx.dlssOutputOverride != nullptr) {
            auto* oObj = gCtx.dlssOutputOverride;
            if (oObj->kind == Dx12Object::Kind::Texture && oObj->resource) {
                retainObjectForRecording(ctx, oObj);
                overrideRaw = reinterpret_cast<void*>(oObj->resource.Get());
            }
        }
        const int32_t outputResult = mcdr_dlss_set_output_texture(overrideRaw);
        if (outputResult < 0) return reject("output texture registration failed");
    }
    const int32_t created = mcdr_dlss_create(ctx->commandList, &resolved,
                                             tl, ctx);
    if (created != 1) {
        return reject("feature creation failed", created);
    }
    if (ctx->inRenderPass) {
        dbgLogWarn("a render pass was still open at the DLSS evaluate (inRenderPass=1); ending it "
            "so NGX's compute dispatch is legal. The caller is expected to begin its own pass "
            "afterwards — nothing is restarted here.");
        if (auto ended = endRenderPass(ctx); !ended) {
            gDlssLastFailure = std::string("DLSS endRenderPass failed: ") + ended.error().message;
            return -1;
        }
    }
    const int32_t evaluated = mcdr_dlss_evaluate(ctx->commandList, &resolved, tl, ctx);
    restoreDrawHeap(ctx);
    if (evaluated <= 0) {
        return reject("evaluate failed", evaluated);
    }
    gDlssLastFailure.clear();
    return evaluated;
}

int32_t invalidateReconstructionInputs(void* rawContext) {
    auto* context = static_cast<CommandContext*>(rawContext);
    if (!context) return 0;
    if (!waitForRenderThreadSubmit()) {
        invalidatePreparedReconstructionHistory();
        return 0;
    }
    invalidatePreparedReconstructionHistory();
    if (context->submissionFailed.load()) return 0;
    return mcdr_dlss_invalidate_inputs();
}

int setDlssOutput(mcdr_object* tex) {
    if (tex == nullptr) {
        if (mcdr_dlss_set_output_texture(nullptr) < 0) return -1;
        gCtx.dlssOutputOverride = nullptr;
        gCtx.dlssOutputOverrideLease.reset();
        dbgLogInfo("DLSS output override cleared (back to the private fallback)");
        return 0;
    }
    auto* obj = tex;
    if (obj->kind != Dx12Object::Kind::Texture || !obj->resource) {
        dbgLogError("mcdr_dx12SetDlssOutput got a handle that is not a live texture "
                    "(kind=%d); ignored",
                    static_cast<int>(obj->kind));
        return -1;
    }
    auto lease = retainObjectLease(obj);
    const int32_t r = mcdr_dlss_set_output_texture(obj->resource.Get());
    if (r < 0) return -1;
    gCtx.dlssOutputOverride = tex;
    gCtx.dlssOutputOverrideLease = std::move(lease);
    dbgLogInfo("DLSS output override accepted (raw resource %p); the evaluate will write "
               "there instead of the private UAV texture",
               static_cast<void*>(obj->resource.Get()));
    return r == 1 ? 1 : 0;
}

int setDlssQuality(int tier) {
    if (tier < 0 || tier > 4) {
        dbgLogError("invalid DLSS quality tier %d (valid: 0=Performance 1=Balanced "
                    "2=Quality 3=DLAA)",
                    tier);
        return -1;
    }
    const int prev = gCtx.dlssQualityTier;
    gCtx.dlssQualityTier = tier;
    if (tier != prev) {
        mcdr_dlss_request_quality(tier);
        dbgLogInfo("DLSS quality tier = %d (%s) — the feature will be recreated on the next "
                   "frame",
                   tier, tier == 0
                             ? "Performance"
                             : (tier == 1 ? "Balanced" : (tier == 2 ? "Quality" : "DLAA")));
    }
    return tier;
}

int setDlssRenderPreset(int preset) {
    if (preset < 0 || preset > 15) {
        dbgLogError("invalid DLSS render preset %d (valid: 0=Default 5=E 6=F 10=J 11=K "
                    "12=L 13=M)",
                    preset);
        return -1;
    }
    const int prev = gCtx.dlssPreset;
    gCtx.dlssPreset = preset;
    if (preset != prev) {
        mcdr_dlss_request_preset(preset);
        dbgLogInfo("DLSS render preset = %d — the feature will be recreated on the next "
                   "frame",
                   preset);
    }
    return preset;
}

int snapshotDlssDepth(CommandContext* ctx, mcdr_object* depthHandle) {
    if (ctx == nullptr || ctx->commandList == nullptr || depthHandle == nullptr) {
        return 0;
    }
    auto* obj = depthHandle;
    ID3D12Resource* res = (obj != nullptr) ? obj->resource.Get() : nullptr;
    if (res == nullptr) {
        return 0;
    }
    DlssTransitionFn tl = [](void* opaqueCtx, void* resource, int32_t toState) noexcept {
        auto* c = static_cast<CommandContext*>(opaqueCtx);
        if (c == nullptr || resource == nullptr) {
            return;
        }
        transitionTo(c, static_cast<ID3D12Resource*>(resource), D3D12_RESOURCE_STATE_COMMON,
                     static_cast<D3D12_RESOURCE_STATES>(toState));
    };
    DlssQueryStateFn queryState = [](void* opaqueCtx, void* resource) noexcept -> int32_t {
        auto* c = static_cast<CommandContext*>(opaqueCtx);
        if (c == nullptr || resource == nullptr) {
            return D3D12_RESOURCE_STATE_COMMON;
        }
        auto it = c->resourceState.find(static_cast<ID3D12Resource*>(resource));
        return it != c->resourceState.end()
                   ? it->second
                   : D3D12_RESOURCE_STATE_COMMON;
    };
    return mcdr_dlss_snapshot_depth(ctx->commandList,
                                    res, tl, ctx, queryState);
}

int queryDlss(char* out, int cap) {
    if (cap < 0 || (cap > 0 && out == nullptr)) {
        return -1;
    }
    const auto fail = [out, cap](const char* what) {
        if (out != nullptr && cap > 0) {
            std::snprintf(out, static_cast<size_t>(cap), "%s", what);
        }
        return 0;
    };
    if (auto d = ensureDevice(); !d) {
        return fail("device not created");
    }
    wireDlssImpl();
    if (!gCtx.rtx.ngxRuntime) {
        return fail(gCtx.rtx.ngxNote.empty() ? "ngx runtime not found" : gCtx.rtx.ngxNote.c_str());
    }
    if (mcdr_dlss_can_run(gCtx.device.Get()) != 1) {
        if (gCtx.rtx.dlssQueried && !gCtx.rtx.dlssSuperResolution) {
            char why[192] = {};
            std::snprintf(why, sizeof(why), "NGX init failed and the adapter reports no DLSS: %s",
                          gCtx.rtx.dlssSuperResolutionWhy.empty()
                              ? "unknown"
                              : gCtx.rtx.dlssSuperResolutionWhy.c_str());
            return fail(why);
        }
        return fail("NGX init failed (see the DLSS WARN line)");
    }
    char note[256] = {};
    char optimal[256] = {};
    char runtime[512] = {};
    uint32_t flags = 0;
    mcdr_dlss_query(note, sizeof(note), optimal, sizeof(optimal), runtime, sizeof(runtime), &flags);
    if (out != nullptr && cap > 0) {
        std::snprintf(out, static_cast<size_t>(cap), "%s | %s | runtime=%s | flags=0x%X", note,
                      optimal[0] != '\0' ? optimal : "(no optimal settings yet)",
                      runtime[0] != '\0' ? runtime : "(unknown)",
                      static_cast<unsigned>(flags));
    }
    return 1;
}

namespace {

HANDLE gEvtBeginFrame = nullptr;
HANDLE gEvtRecordingReady = nullptr;
HANDLE gEvtCommandsReady = nullptr;
HANDLE gEvtSubmitDone = nullptr;
HANDLE gRenderThread = nullptr;

std::atomic<bool> gRenderThreadBusy{false};
std::atomic<int> gAsyncSubmissionResult{0};

std::mutex gPresentMtx;
std::condition_variable gPresentCv;
UINT64 gSubmittedFrames = 0;
UINT64 gPresentedFrames = 0;
std::atomic<bool> gPresentRetirementFailed{false};

unsigned __stdcall renderThreadFunc(void*) {
    // The next recording waits for this thread to publish its submission fence.
    if (!SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL)) {
        const auto error = GetLastError();
        dbgLogWarn("renderThread: priority change failed (%lu)", static_cast<unsigned long>(error));
    }
    dbgLogInfo("renderThread: started tid=%lu", static_cast<unsigned long>(GetCurrentThreadId()));

    while (true) {
        for (;;) {
            if (!gRenderRunning) return 0;
            DWORD r = WaitForSingleObject(gEvtBeginFrame, 500);
            if (r == WAIT_OBJECT_0) break;
            if (r == WAIT_TIMEOUT && !gRenderRunning) return 0;
        }
        if (!gRenderRunning) return 0;
        if (!gAsyncRenderCtx) continue;

        CommandContext* ctx = gAsyncRenderCtx.load(std::memory_order_acquire);
        if (!ctx) continue;

        struct RenderBusyGuard {
            RenderBusyGuard() { gRenderThreadBusy.store(true, std::memory_order_release); }
            ~RenderBusyGuard() { gRenderThreadBusy.store(false, std::memory_order_release); }
        };
        [[maybe_unused]] RenderBusyGuard renderBusyGuard;

        dbgLogDebug("renderThread: wake ctx=%p listOpen=%d", reinterpret_cast<void*>(ctx), ctx->listOpen);

        dbgLogDebug("renderThread: signaling recordingReady ctx=%p", reinterpret_cast<void*>(ctx));
        SetEvent(gEvtRecordingReady);

        dbgLogDebug("renderThread: waiting for gEvtCommandsReady ctx=%p", reinterpret_cast<void*>(ctx));
        static const bool sProf = (getenv("DX12_PROF") != nullptr);
        static UINT64 sProfFrames = 0;
        static double sProfWaitCmdMs = 0.0, sProfSubmitMs = 0.0, sProfPresentMs = 0.0;
        const double tProfWait0 = sProf ? nowMs() : 0.0;
        int commandsWaitLoops = 0;
        bool commandsReady = false;
        for (;;) {
            if (!gRenderRunning) {
                return 0;
            }
            DWORD r = WaitForSingleObject(gEvtCommandsReady, 500);
            if (r == WAIT_OBJECT_0) {
                if (!gRenderRunning) return 0;
                dbgLogDebug("renderThread: commandsReady ctx=%p", reinterpret_cast<void*>(ctx));
                commandsReady = true;
                break;
            }
            if (r == WAIT_TIMEOUT && !gRenderRunning) {
                return 0;
            }
            if (++commandsWaitLoops >= 10) {
                dbgLogError("renderThread: commandsReady timeout after %ds, aborting frame ctx=%p",
                            commandsWaitLoops * 500 / 1000, reinterpret_cast<void*>(ctx));
                fgAbortDisplayFrame(ctx);
                failDisplayPresentSubmission(ctx);
                gAsyncSubmissionResult.store(-1, std::memory_order_release);
                SetEvent(gEvtSubmitDone);
                break;
            }
        }
        if (!commandsReady) continue;

        const double tProfWait1 = sProf ? nowMs() : 0.0;
        auto submitRes = submitCommandList(ctx);
        const double tProfSubmit1 = sProf ? nowMs() : 0.0;
        if (!submitRes) {
            dbgLogError("renderThread: submitCommandList FAILED: %s",
                        errorMessage(submitRes.error()).c_str());
            failDisplayPresentSubmission(ctx);
            gAsyncSubmissionResult.store(ctx->recordingFailed.load(std::memory_order_acquire) &&
                                         !ctx->submissionFailed.load(std::memory_order_acquire)
                                             ? 2
                                             : -1, std::memory_order_release);
            SetEvent(gEvtSubmitDone);
            continue;
        }
        [[maybe_unused]] const UINT64 value = *submitRes;
        const UINT64 completed = ctx->fence->GetCompletedValue();
        const auto oldest = std::ranges::min_element(ctx->slotFence);
        const auto nextSlot = static_cast<UINT>(oldest - std::begin(ctx->slotFence));
        if (completed != UINT64_MAX && *oldest <= completed && nextSlot != ctx->currentListSlot &&
            SUCCEEDED(ctx->allocators[nextSlot]->Reset())) {
            ctx->resetAllocatorSlot = nextSlot;
        }
        const auto frameGenerationTicket = fgDisplayFrameTicket(ctx);

        Dx12Surface* s = getActiveSurface();
        const int bbIdx = s ? s->currentImageIndex : -1;

        DBG_LOG_DEBUG("renderThread: submit done v=%llu qf=%llu", (unsigned long long)value,
                      (unsigned long long)gCtx.queueFenceValue);

        gAsyncOwnsPresent = true;
        {
            std::lock_guard<std::mutex> lk(gPresentMtx);
            ++gSubmittedFrames;
        }
        gAsyncSubmissionResult.store(1, std::memory_order_release);
        SetEvent(gEvtSubmitDone);

        dbgLogDebug("renderThread: about to presentSurface qf=%llu bbIdx=%d",
                    static_cast<unsigned long long>(gCtx.queueFenceValue), bbIdx);
        auto presentResult = presentSurface(s, frameGenerationTicket);
        if (sProf) {
            const double tProfPresent1 = nowMs();
            sProfWaitCmdMs += tProfWait1 - tProfWait0;
            sProfSubmitMs += tProfSubmit1 - tProfWait1;
            sProfPresentMs += tProfPresent1 - tProfSubmit1;
            if (++sProfFrames % 300 == 0) {
                constexpr double inv = 1.0 / 300.0;
                dbgLogDebug(
                    "P3-native prof n=300: waitCommands=%.2fms close+exec+signal=%.2fms present=%.2fms",
                    sProfWaitCmdMs * inv, sProfSubmitMs * inv, sProfPresentMs * inv);
                sProfWaitCmdMs = sProfSubmitMs = sProfPresentMs = 0.0;
            }
        }
        if (s && bbIdx >= 0 && !s->hybrid) {
            std::lock_guard<std::mutex> queueLock(gQueueSubmissionMutex);
            const UINT64 pv = gCtx.queueFenceValue < UINT64_MAX - 1 ? ++gCtx.queueFenceValue : 0;
            const HRESULT presentSignal = pv ? gCtx.queue->Signal(gCtx.queueFence.Get(), pv) : E_FAIL;
            if (FAILED(presentSignal)) {
                presentResult.retirementState = MCDR_PRESENT_RETIREMENT_UNKNOWN;
                dbgLogError("Post-Present signal failed (0x%08X)", static_cast<unsigned>(presentSignal));
            } else {
                publishRetirementFence(pv);
                presentResult.presentQueueFenceValue = pv;
                presentResult.retirementState = MCDR_PRESENT_RETIREMENT_SIGNALLED;
            }
        }
        completeDisplayPresentReceipt(frameGenerationTicket, presentResult);
        {
            std::lock_guard<std::mutex> lk(gPresentMtx);
            ++gPresentedFrames;
        }
        gPresentCv.notify_all();
        retirePresentedFrame();

        dbgLogDebug("renderThread: frame done, looping back");
    }

    return 0;
}

}

std::atomic<bool> gRenderRunning{false};
std::atomic<CommandContext*> gAsyncRenderCtx{nullptr};
std::atomic<bool> gAsyncOwnsPresent{false};

bool waitForPendingPresents(unsigned timeoutMs) {
    std::unique_lock<std::mutex> lk(gPresentMtx);
    if (gPresentedFrames >= gSubmittedFrames) return !gPresentRetirementFailed.
        load(std::memory_order_acquire);
    frame_calls::Duration timing(FrameCall::PendingPresentWaitNanos);
    const auto completed = gPresentCv.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                                               [] { return gPresentedFrames >= gSubmittedFrames; });
    timing.finish();
    if (!completed) {
        dbgLogError("waitForPendingPresents: TIMEOUT submitted=%llu presented=%llu (render thread stalled)",
                    static_cast<unsigned long long>(gSubmittedFrames),
                    static_cast<unsigned long long>(gPresentedFrames));
        return false;
    }
    return !gPresentRetirementFailed.load(std::memory_order_acquire);
}

bool waitForRenderThreadSubmit() {
    if (!gRenderRunning) return waitForPendingPresents();
    if (!gRenderThreadBusy.load(std::memory_order_acquire)) {
        return waitForPendingPresents();
    }
    const double p98t0 = nowMs();
    SetEvent(gEvtBeginFrame);
    DWORD r = WaitForSingleObject(gEvtSubmitDone, 10000);
    const double p98submitDoneMs = nowMs() - p98t0;
    if (r != WAIT_OBJECT_0) {
        dbgLogWarn("waitForRenderThreadSubmit: timeout (render thread may be stuck)");
        return false;
    }
    const double p98t1 = nowMs();
    const bool presentsComplete = waitForPendingPresents();
    const double p98presentsMs = nowMs() - p98t1;
    if (p98submitDoneMs > 30.0 || p98presentsMs > 30.0) {
        dbgLogInfo("waitForRenderThreadSubmit: submitDone=%.1f ms (waitResult=%lu) pendingPresents=%.1f ms",
                   p98submitDoneMs, static_cast<unsigned long>(r), p98presentsMs);
    }
    return presentsComplete;
}

mcdr::Result<void> beginDisplayPresentReceipt(const FgPresentTicket& ticket, DisplayFrameRecording mode) {
    auto* context = static_cast<CommandContext*>(ticket.context);
    if (!context) return {};
    std::lock_guard lock(gPresentMtx);
    auto& result = context->displayPresentResult;
    if (result.phase == DisplayPresentPhase::Awaiting || result.phase == DisplayPresentPhase::Terminal) {
        auto& previous = context->priorDisplayPresentResult;
        if (mode != DisplayFrameRecording::Independent || previous.phase != DisplayPresentPhase::Empty ||
            result.receipt.submissionState != MCDR_SUBMISSION_SUBMITTED)
            return mcdr::err("display.receipt", "Previous display result has not been consumed");
        previous = result;
    }
    result = {};
    result.phase = DisplayPresentPhase::Awaiting;
    result.receipt.schemaVersion = MCDR_PRESENT_RECEIPT_SCHEMA_VERSION;
    result.receipt.structSize = sizeof(mcdr_present_receipt_v1);
    result.receipt.serial = ticket.serial;
    result.receipt.providerGeneration = ticket.providerGeneration;
    return {};
}

void attachDisplayPresentIdentity(void* opaqueContext, const mcdr_frame_identity& identity,
                                  uint64_t historyGeneration) {
    auto* context = static_cast<CommandContext*>(opaqueContext);
    if (!context) return;
    std::lock_guard lock(gPresentMtx);
    auto& result = context->displayPresentResult;
    if (result.phase != DisplayPresentPhase::Awaiting) return;
    result.receipt.identity = identity;
    result.receipt.historyGeneration = historyGeneration;
}

void queueDisplayPresentReceipt(const FgPresentTicket& ticket, uint32_t submissionState) {
    auto* context = static_cast<CommandContext*>(ticket.context);
    if (!context) return;
    std::lock_guard lock(gPresentMtx);
    auto& result = context->displayPresentResult;
    if (result.phase != DisplayPresentPhase::Awaiting || result.receipt.serial != ticket.serial) return;
    result.receipt.submissionState = submissionState;
    if (submissionState == MCDR_SUBMISSION_SUBMITTED) {
        result.receipt.commandFenceValue = ticket.fenceValue;
        result.receipt.submitQueueFenceValue = context->lastSubmitQueueFence;
    }
}

void failDisplayPresentSubmission(void* opaqueContext) {
    auto* context = static_cast<CommandContext*>(opaqueContext);
    if (!context) return;
    {
        std::lock_guard lock(gPresentMtx);
        auto& result = context->displayPresentResult;
        if (result.phase != DisplayPresentPhase::Awaiting) return;
        const bool rejected = context->recordingFailed.load(std::memory_order_acquire) &&
                              !context->submissionFailed.load(std::memory_order_acquire);
        result.receipt.submissionState = rejected ? MCDR_SUBMISSION_FAILED : MCDR_SUBMISSION_UNKNOWN;
        result.receipt.presentOutcome = rejected ? MCDR_PRESENT_CANCELLED : MCDR_PRESENT_UNKNOWN;
        result.receipt.retirementState = rejected
                                             ? MCDR_PRESENT_RETIREMENT_NOT_REQUIRED
                                             : MCDR_PRESENT_RETIREMENT_UNKNOWN;
        result.phase = DisplayPresentPhase::Terminal;
    }
    gPresentCv.notify_all();
}

void cancelDisplayPresentReceipt(void* opaqueContext) {
    auto* context = static_cast<CommandContext*>(opaqueContext);
    if (!context) return;
    {
        std::lock_guard lock(gPresentMtx);
        auto& result = context->displayPresentResult;
        if (result.phase != DisplayPresentPhase::Awaiting) return;
        result.receipt.presentOutcome = MCDR_PRESENT_CANCELLED;
        result.receipt.retirementState = MCDR_PRESENT_RETIREMENT_NOT_REQUIRED;
        result.phase = DisplayPresentPhase::Terminal;
    }
    gPresentCv.notify_all();
}

void completeDisplayPresentReceipt(const FgPresentTicket& ticket, const SurfacePresentResult& present) {
    if (present.retirementState == MCDR_PRESENT_RETIREMENT_UNKNOWN)
        gPresentRetirementFailed.store(true, std::memory_order_release);
    auto* context = static_cast<CommandContext*>(ticket.context);
    if (!context) return;
    {
        std::lock_guard lock(gPresentMtx);
        auto& result = context->priorDisplayPresentResult.receipt.serial == ticket.serial
                           ? context->priorDisplayPresentResult
                           : context->displayPresentResult;
        if (result.phase != DisplayPresentPhase::Awaiting || result.receipt.serial != ticket.serial) return;
        result.receipt.presentOutcome = present.outcome;
        result.receipt.dxgiStatus = present.dxgiStatus;
        result.receipt.flags = present.flags;
        result.receipt.outputFrameCount = present.outputFrameCount;
        result.receipt.presentQueueFenceValue = present.presentQueueFenceValue;
        result.receipt.retirementState = present.retirementState;
        result.phase = DisplayPresentPhase::Terminal;
    }
    gPresentCv.notify_all();
}

mcdr::Result<int32_t> settleDisplayFrame(void* opaqueContext, uint64_t timeoutMs,
                                         void* opaqueReceipt, uint32_t byteCount) {
    auto* context = static_cast<CommandContext*>(opaqueContext);
    auto* output = static_cast<mcdr_present_receipt_v1*>(opaqueReceipt);
    if (!context || !output || byteCount != sizeof(*output))
        return mcdr::err("display.receipt", "Invalid display settlement context or receipt");
    *output = {};
    output->schemaVersion = MCDR_PRESENT_RECEIPT_SCHEMA_VERSION;
    output->structSize = sizeof(*output);
    std::unique_lock lock(gPresentMtx);
    auto& previous = context->priorDisplayPresentResult;
    auto& result = previous.phase != DisplayPresentPhase::Empty ? previous : context->displayPresentResult;
    if (result.phase == DisplayPresentPhase::Empty || result.phase == DisplayPresentPhase::Consumed)
        return MCDR_DISPLAY_SETTLE_EMPTY;
    const auto timeout = std::chrono::milliseconds(std::min<uint64_t>(timeoutMs, 0xFFFFFFF0ULL));
    if (result.phase != DisplayPresentPhase::Terminal) {
        if (timeoutMs == 0) {
            *output = result.receipt;
            return MCDR_DISPLAY_SETTLE_TIMEOUT;
        }
        frame_calls::Duration timing(FrameCall::SettlePresentWaitNanos);
        const auto completed = gPresentCv.wait_for(lock, timeout, [&] {
            return result.phase == DisplayPresentPhase::Terminal;
        });
        timing.finish();
        if (!completed) {
            *output = result.receipt;
            return MCDR_DISPLAY_SETTLE_TIMEOUT;
        }
    }
    *output = result.receipt;
    if (output->submissionState == MCDR_SUBMISSION_UNKNOWN ||
        output->retirementState == MCDR_PRESENT_RETIREMENT_UNKNOWN)
        return MCDR_DISPLAY_SETTLE_SUBMISSION_UNKNOWN;
    result = {};
    return MCDR_DISPLAY_SETTLE_COMPLETE;
}

mcdr::Result<void> abortDisplayFrame(void* opaqueContext) {
    auto* context = static_cast<CommandContext*>(opaqueContext);
    if (context == nullptr) return mcdr::err("abortDisplayFrame", "Null command context");
    std::lock_guard<std::mutex> submissionLock(gAsyncSubmissionMutex);
    const auto initialTicket = fgDisplayFrameTicket(context);
    if (gAsyncRenderCtx.load(std::memory_order_acquire) == context) {
        if (!gRenderRunning || !gEvtSubmitDone)
            return mcdr::err("abortDisplayFrame",
                             "Asynchronous renderer still owns the context but is not running");
        if (WaitForSingleObject(gEvtSubmitDone, 10'000) != WAIT_OBJECT_0)
            return mcdr::err("abortDisplayFrame",
                             "Asynchronous command submission did not finish within 10 seconds");
        const int result = gAsyncSubmissionResult.load(std::memory_order_acquire);
        if ((result != 1 && result != 2) || context->submissionFailed.load())
            return mcdr::err("abortDisplayFrame",
                             "Asynchronous command submission failed; context ownership retained");
        gAsyncRenderCtx = nullptr;
    }
    if (!waitForPendingPresents(2'000))
        return mcdr::err("abortDisplayFrame",
                         "Pending Present did not finish or its retirement signal failed");
    auto* surface = getActiveSurface();
    std::unique_lock<std::mutex> presentLock;
    if (surface) presentLock = std::unique_lock<std::mutex>(surface->presentMutex);
    std::lock_guard<std::mutex> queueLock(gQueueSubmissionMutex);
    if (context->submissionFailed.load())
        return mcdr::err("abortDisplayFrame", "Command submission failed; resources retained");
    if (context->inRenderPass)
        return mcdr::err("abortDisplayFrame", "Command context still has an open render pass");
    const bool rejected = context->recordingFailed.load(std::memory_order_acquire);
    if (context->listOpen && !rejected) {
        const auto submitted = submitRecordedCommandList(context, GpuDirectSubmitKind::CancelDrain);
        if (!submitted) return mcdr::err("abortDisplayFrame", errorMessage(submitted.error()));
    }
    if (context->fenceValue != 0) {
        const auto waited = waitForFenceValue(context, context->fenceValue, 5'000'000'000ULL);
        if (!waited) {
            context->submissionFailed = true;
            return mcdr::err("abortDisplayFrame", errorMessage(waited.error()));
        }
        publishCompletedGpuListTimings(*context, *waited);
    }
    if (rejected) {
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        HRESULT result = gCtx.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                             IID_PPV_ARGS(&allocator));
        if (SUCCEEDED(result))
            result = gCtx.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                    allocator.Get(), nullptr, IID_PPV_ARGS(&list));
        if (SUCCEEDED(result)) result = list->Close();
        ComPtr<ID3D12GraphicsCommandList10> workGraphList;
        if (SUCCEEDED(result)) {
            const HRESULT workGraphInterface = list.As(&workGraphList);
            if (FAILED(workGraphInterface) && (workGraphInterface != E_NOINTERFACE ||
                                               gCtx.caps.workGraphsTier >= D3D12_WORK_GRAPHS_TIER_1_0))
                result = workGraphInterface;
        }
        if (FAILED(result))
            return mcdr::err("abortDisplayFrame",
                             "Could not replace rejected recording: " + formatBackendResult(result));
        {
            std::lock_guard recordingLock(gRecordingContextsMutex);
            gRecordingContexts.erase(context->commandList);
            context->commandList = nullptr;
            context->workGraphCommandList = nullptr;
            context->commandLists[context->currentListSlot].Reset();
            context->workGraphCommandLists[context->currentListSlot].Reset();
            context->allocators[context->currentListSlot] = std::move(allocator);
            context->resetAllocatorSlot = UINT_MAX;
            context->commandLists[context->currentListSlot] = std::move(list);
            context->workGraphCommandLists[context->currentListSlot] = std::move(workGraphList);
            context->commandList = context->commandLists[context->currentListSlot].Get();
            context->workGraphCommandList = context->workGraphCommandLists[context->currentListSlot].Get();
            gRecordingContexts.emplace(context->commandList, context);
        }
        if (context->listOpen && gOpenListCount > 0) --gOpenListCount;
        context->listOpen = 0;
        context->gpuTiming.slots[context->currentListSlot] = {};
        context->recordingLeases[context->currentListSlot].clear();
        releaseRecordingReferences(context, context->currentListSlot);
        if (context->recordingDiscarded) context->recordingDiscarded->store(true, std::memory_order_release);
        context->recordingDiscarded.reset();
        context->recordingIdentity.reset();
        context->occlusionEpochResource = nullptr;
        context->controlIdentity.reset();
        context->resourceState.clear();
        context->subresourceState.clear();
        context->activeColorTargets.clear();
        context->activeColorTargetsTouched.clear();
        context->activeDepthTarget = nullptr;
        context->activeAttachmentRanges.clear();
        context->activePassRtvs.clear();
        context->activePassDsv = {};
        context->activeMotionRtv = {};
        context->activeMotionTarget = nullptr;
        context->additionalColorRtv = {};
        context->additionalColorTarget = nullptr;
        context->activePassBoundColorCount = UINT_MAX;
        context->rasterMotionWorldColor = nullptr;
        context->rasterMotionWorldDepth = nullptr;
        context->rasterMotionTarget = nullptr;
        context->rasterMotionLeases.clear();
        context->rasterMotionSelected = false;
        context->colorTargetsWritten = false;
        context->currentPipeline = nullptr;
        invalidateGraphicsInputBindings(context, true);
        context->graphicsInputRanges.clear();
        context->shadingRateImageBound = nullptr;
        context->rtvCache.clear();
        context->dsvCache.clear();
        context->vanillaFrameState.reset();
        invalidatePreparedReconstructionHistory();
    }
    const auto currentTicket = fgDisplayFrameTicket(context);
    if (currentTicket.serial != 0 && currentTicket.serial != initialTicket.serial)
        return mcdr::err("abortDisplayFrame", "Display frame changed while waiting for cancellation");
    if (currentTicket.serial != 0) fgAbortDisplayFrame(currentTicket);
    if (surface && initialTicket.serial != 0 &&
        ((surface->frameGenerationTicket.serial == 0 && currentTicket.serial == initialTicket.serial) ||
         (surface->frameGenerationTicket.context == context &&
          surface->frameGenerationTicket.serial == initialTicket.serial))) {
        surface->frameGenerationTicket = {};
        surface->blittedThisFrame.store(false, std::memory_order_release);
        surface->currentImageIndex = -1;
        surface->bufferHeld.store(false, std::memory_order_release);
    }
    if (currentTicket.serial != 0 && mcdr_dlss_inputs_ready_for_present() != 1)
        return mcdr::err("abortDisplayFrame",
                         "Frame generation input invalidation failed; resources retained");
    cancelDisplayPresentReceipt(context);
    if (rejected) context->recordingFailed.store(false, std::memory_order_release);
    return {};
}

bool initAsyncRenderer(UINT) {
    std::lock_guard<std::mutex> submissionLock(gAsyncSubmissionMutex);
    if (auto devRes = ensureDevice(); !devRes) {
        dbgLogError("initAsyncRenderer: ensureDevice failed: %s", errorMessage(devRes.error()).c_str());
        return false;
    }
    if (gRenderRunning) return true;
    if (gRenderThread || gEvtBeginFrame || gEvtRecordingReady || gEvtCommandsReady || gEvtSubmitDone) {
        return false;
    }

    const auto closeEvents = [] {
        for (auto* event : {&gEvtBeginFrame, &gEvtRecordingReady, &gEvtCommandsReady, &gEvtSubmitDone}) {
            if (*event) {
                CloseHandle(*event);
                *event = nullptr;
            }
        }
    };
    gEvtBeginFrame = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    gEvtRecordingReady = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    gEvtCommandsReady = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    gEvtSubmitDone = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!gEvtBeginFrame || !gEvtRecordingReady || !gEvtCommandsReady || !gEvtSubmitDone) {
        dbgLogError("initAsyncRenderer: CreateEvent failed");
        closeEvents();
        return false;
    }

    gAsyncRenderCtx = nullptr;
    {
        std::lock_guard<std::mutex> lk(gPresentMtx);
        gSubmittedFrames = 0;
        gPresentedFrames = 0;
        gPresentRetirementFailed.store(false, std::memory_order_release);
    }
    gRenderRunning = true;
    gRenderThread = reinterpret_cast<HANDLE>(
        _beginthreadex(nullptr, 0, renderThreadFunc, nullptr, 0, nullptr));
    if (!gRenderThread) {
        gRenderRunning = false;
        closeEvents();
        dbgLogError("initAsyncRenderer: worker creation failed");
        return false;
    }

    dbgLogInfo("initAsyncRenderer: started render thread");
    return true;
}

bool destroyAsyncRenderer() {
    std::lock_guard<std::mutex> submissionLock(gAsyncSubmissionMutex);
    if (gAsyncRenderCtx.load(std::memory_order_acquire) &&
        gAsyncSubmissionResult.load(std::memory_order_acquire) == 0 && gRenderRunning) {
        if (WaitForSingleObject(gEvtSubmitDone, 10000) != WAIT_OBJECT_0) {
            dbgLogError("destroyAsyncRenderer: submission remains pending; retaining renderer");
            return false;
        }
    }

    gRenderRunning = false;

    if (gRenderThread) {
        SetEvent(gEvtBeginFrame);
        SetEvent(gEvtRecordingReady);
        SetEvent(gEvtCommandsReady);
        if (WaitForSingleObject(gRenderThread, 10000) != WAIT_OBJECT_0) {
            dbgLogError("destroyAsyncRenderer: worker termination timed out; retaining renderer");
            return false;
        }
        CloseHandle(gRenderThread);
        gRenderThread = nullptr;
    }

    if (gCtx.device) {
        if (auto idle = deviceWaitIdle(); !idle) {
            dbgLogError("destroyAsyncRenderer: GPU remains active; retaining renderer: %s",
                        errorMessage(idle.error()).c_str());
            return false;
        }
    }

    if (gEvtBeginFrame) {
        CloseHandle(gEvtBeginFrame);
        gEvtBeginFrame = nullptr;
    }
    if (gEvtRecordingReady) {
        CloseHandle(gEvtRecordingReady);
        gEvtRecordingReady = nullptr;
    }
    if (gEvtCommandsReady) {
        CloseHandle(gEvtCommandsReady);
        gEvtCommandsReady = nullptr;
    }
    if (gEvtSubmitDone) {
        CloseHandle(gEvtSubmitDone);
        gEvtSubmitDone = nullptr;
    }
    gAsyncRenderCtx = nullptr;
    dbgLogInfo("destroyAsyncRenderer: done");
    return true;
}

mcdr::Result<void> asyncRenderBeginFrame(CommandContext* ctx) {
    std::lock_guard<std::mutex> submissionLock(gAsyncSubmissionMutex);
    if (!ctx || ctx->submissionFailed || ctx->recordingFailed.load(std::memory_order_acquire)) {
        return mcdr::err("asyncRenderBeginFrame", "asyncRenderBeginFrame: invalid or failed context");
    }
    if (!gRenderRunning) {
        gAsyncOwnsPresent = false;
        return mcdr::err("asyncRenderBeginFrame", "asyncRenderBeginFrame: renderer not running");
    }
    if (getActiveSurface() == nullptr) {
        dbgLogInfo("asyncRenderBeginFrame: no active surface, fallback sync");
        gAsyncOwnsPresent = false;
        return mcdr::err("asyncRenderBeginFrame", "asyncRenderBeginFrame: no active surface, fallback sync");
    }
    if (gAsyncRenderCtx != nullptr) {
        return mcdr::err("asyncRenderBeginFrame", "asyncRenderBeginFrame: previous frame not complete");
    }
    gAsyncRenderCtx = ctx;
    queueDisplayPresentReceipt(fgDisplayFrameTicket(ctx), MCDR_SUBMISSION_QUEUED);
    gAsyncSubmissionResult.store(0, std::memory_order_release);
    gAsyncOwnsPresent = false;
    ResetEvent(gEvtRecordingReady);
    ResetEvent(gEvtCommandsReady);
    ResetEvent(gEvtSubmitDone);
    SetEvent(gEvtBeginFrame);
    dbgLogDebug("asyncRenderBeginFrame: signaled beginFrame ctx=%p prevFence=%llu",
                reinterpret_cast<void*>(ctx), static_cast<unsigned long long>(ctx->prevFenceValue));
    return {};
}

int settleCommandSubmissionV1(CommandContext* ctx, uint64_t timeoutMs, uint64_t* submittedFence) {
    if (!submittedFence) return MCDR_COMMAND_OUTCOME_INVALID;
    *submittedFence = 0;
    std::lock_guard submissionLock(gAsyncSubmissionMutex);
    if (!ctx || gAsyncRenderCtx.load(std::memory_order_acquire) != ctx)
        return MCDR_COMMAND_OUTCOME_INVALID;
    if (!gRenderRunning || !gEvtSubmitDone) return MCDR_COMMAND_OUTCOME_SUBMISSION_UNKNOWN;
    const DWORD waitMs = timeoutMs > 0xFFFFFFF0ULL ? 0xFFFFFFF0UL : static_cast<DWORD>(timeoutMs);
    frame_calls::Duration timing(FrameCall::SubmitWaitNanos);
    const DWORD waited = WaitForSingleObject(gEvtSubmitDone, waitMs);
    timing.finish();
    if (waited == WAIT_TIMEOUT) return MCDR_COMMAND_OUTCOME_OWNERSHIP_PENDING;
    if (waited != WAIT_OBJECT_0 || ctx->submissionFailed.load(std::memory_order_acquire))
        return MCDR_COMMAND_OUTCOME_SUBMISSION_UNKNOWN;
    const int result = gAsyncSubmissionResult.load(std::memory_order_acquire);
    if (result == 2 && ctx->recordingFailed.load(std::memory_order_acquire)) {
        gAsyncRenderCtx = nullptr;
        return MCDR_COMMAND_OUTCOME_RECORDING_REJECTED;
    }
    if (result != 1) return MCDR_COMMAND_OUTCOME_SUBMISSION_UNKNOWN;
    *submittedFence = ctx->fenceValue;
    gAsyncRenderCtx = nullptr;
    return MCDR_COMMAND_OUTCOME_SUBMITTED;
}

mcdr::Result<void> asyncRenderWaitComplete(CommandContext* ctx, UINT64 timeoutMs) {
    std::lock_guard<std::mutex> submissionLock(gAsyncSubmissionMutex);
    if (!ctx || gAsyncRenderCtx.load(std::memory_order_acquire) != ctx) {
        return mcdr::err("asyncRenderWaitComplete",
                         "asyncRenderWaitComplete: context does not own submission");
    }
    if (!gRenderRunning) {
        return mcdr::err("asyncRenderWaitComplete", "asyncRenderWaitComplete: renderer not running");
    }
    DWORD waitMs = timeoutMs > 0xFFFFFFF0ULL ? 0xFFFFFFF0UL : static_cast<DWORD>(timeoutMs);
    DWORD r = WaitForSingleObject(gEvtSubmitDone, waitMs);
    if (r == WAIT_OBJECT_0) {
        if (gAsyncSubmissionResult.load(std::memory_order_acquire) != 1 || ctx->submissionFailed) {
            return mcdr::err("asyncRenderWaitComplete",
                             "asyncRenderWaitComplete: submission failed; ownership retained");
        }
        gAsyncRenderCtx = nullptr;
        dbgLogDebug("asyncRenderWaitComplete: OK timeout=%llu", static_cast<unsigned long long>(timeoutMs));
        return {};
    }
    dbgLogWarn("asyncRenderWaitComplete: TIMEOUT timeout=%llu", static_cast<unsigned long long>(timeoutMs));
    return mcdr::err("asyncRenderWaitComplete", "asyncRenderWaitComplete: timeout");
}

bool asyncRenderIsRecordingReady(CommandContext* ctx) {
    if (!ctx || gAsyncRenderCtx.load(std::memory_order_acquire) != ctx) return false;
    if (!gRenderRunning) return false;
    DWORD r = WaitForSingleObject(gEvtRecordingReady, 0);
    return r == WAIT_OBJECT_0;
}

bool asyncRenderWaitRecordingReady(CommandContext* ctx, UINT64 timeoutMs) {
    if (!ctx || gAsyncRenderCtx.load(std::memory_order_acquire) != ctx) return false;
    if (!gRenderRunning) return false;
    DWORD waitMs = timeoutMs > 0xFFFFFFF0ULL ? 0xFFFFFFF0UL : static_cast<DWORD>(timeoutMs);
    DWORD r = WaitForSingleObject(gEvtRecordingReady, waitMs);
    return r == WAIT_OBJECT_0;
}

bool isListOpen(CommandContext* ctx) { return ctx && ctx->listOpen; }

UINT currentDrawFrameSlot(CommandContext* ctx) {
    if (!ctx) return 0;
    return static_cast<UINT>(ctx->fenceValue % kDrawHeapSections);
}

void asyncSendCommandsReady(CommandContext* ctx) {
    if (!ctx || gAsyncRenderCtx.load(std::memory_order_acquire) != ctx) return;
    if (!gRenderRunning) return;
    SetEvent(gEvtCommandsReady);
}

void clearAsyncRenderCtx() {
    std::lock_guard<std::mutex> submissionLock(gAsyncSubmissionMutex);
    if (gAsyncRenderCtx.load(std::memory_order_acquire)) {
        dbgLogWarn("clearAsyncRenderCtx: refusing to discard pending ownership");
    }
}

}
