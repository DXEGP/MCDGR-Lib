#pragma once

#include <windows.h>
#include <d3d12.h>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace d3d12_mc {

enum class FrameCall : std::size_t {
    PushDescriptors,
    CopyDescriptors,
    ExecuteCommandLists,
    ResourceBarrier,
    CreateCommittedResource,
    CommandLists,
    BarrierEntries,
    RenderPasses,
    Draws,
    Dispatches,
    IndirectCalls,
    PipelineBinds,
    PipelineRetains,
    PipelineReleases,
    ResourceBinds,
    DescriptorWrites,
    DescriptorCopies,
    DescriptorHeaps,
    TransientDescriptorSlots,
    ReplayCalls,
    ReplayBytes,
    ReplayNanos,
    SubmitNanos,
    SubmitLockNanos,
    SubmitWaitNanos,
    QueueFenceWaitNanos,
    ContextFenceWaitNanos,
    AcquireNanos,
    PendingPresentWaitNanos,
    SettlePresentWaitNanos,
    PresentNanos,
    HybridPresentNanos,
    HybridThrottleNanos,
    HybridQueueWaits,
    DrawRunBatches,
    BeginCommandListNanos,
    BeginRenderPassNanos,
    AcquireSameAdapterFenceNanos,
    AcquireHybridFenceNanos,
    CopyUploadBufferBytes,
    CopyUploadBufferRegions,
    CopyDeviceBufferBytes,
    CopyDeviceBufferRegions,
    CopyReadbackBufferBytes,
    CopyReadbackBufferRegions,
    CopyFromUploadBufferToTexture,
    CopyFromDeviceBufferToTexture,
    CopyTextureToReadback,
    CopyTextureToDeviceBuffer,
    CopyTextureToTexture,
    DisplayCopyBytes,
    HybridCopyBytes,
    PersistentBatchHits,
    PersistentBatchMisses,
    PersistentBatchValidatedRows,
    PersistentBatchUploadedBytes,
    Count
};

struct FrameCallAverages {
    static constexpr unsigned sampleCount = 300;
    std::array<double, static_cast<std::size_t>(FrameCall::Count)> values{};

    double operator[](FrameCall call) const noexcept {
        return values[static_cast<std::size_t>(call)];
    }
};

namespace frame_calls {

extern std::atomic_bool enabled;
void recordEnabledCall(FrameCall call, std::uint64_t amount) noexcept;

inline void record(FrameCall call, std::uint64_t amount = 1) noexcept {
    if (enabled.load(std::memory_order_relaxed)) recordEnabledCall(call, amount);
}

class Duration {
public:
    explicit Duration(FrameCall metric) noexcept : call(metric) {
        if (enabled.load(std::memory_order_relaxed)) started = Clock::now();
    }

    ~Duration() { finish(); }

    Duration(const Duration&) = delete;
    Duration& operator=(const Duration&) = delete;

    void finish() noexcept {
        if (started == Clock::time_point{}) return;
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - started);
        record(call, static_cast<std::uint64_t>(elapsed.count()));
        started = {};
    }

private:
    using Clock = std::chrono::steady_clock;
    FrameCall call;
    Clock::time_point started{};
};

template <typename Receiver>
void copyDescriptors(const Receiver& receiver, UINT destinationCount,
                     const D3D12_CPU_DESCRIPTOR_HANDLE* destinations, const UINT* destinationSizes,
                     UINT sourceCount, const D3D12_CPU_DESCRIPTOR_HANDLE* sources, const UINT* sourceSizes,
                     D3D12_DESCRIPTOR_HEAP_TYPE type) {
    if (enabled.load(std::memory_order_relaxed)) {
        std::uint64_t copied = destinationCount;
        if (destinationSizes) {
            copied = 0;
            for (UINT range = 0; range < destinationCount; ++range) copied += destinationSizes[range];
        }
        recordEnabledCall(FrameCall::CopyDescriptors, 1);
        recordEnabledCall(FrameCall::DescriptorCopies, copied);
    }
    receiver->CopyDescriptors(destinationCount, destinations, destinationSizes, sourceCount,
                              sources, sourceSizes, type);
}

template <typename Receiver>
void copyDescriptorsSimple(const Receiver& receiver, UINT count, D3D12_CPU_DESCRIPTOR_HANDLE destination,
                           D3D12_CPU_DESCRIPTOR_HANDLE source, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    if (enabled.load(std::memory_order_relaxed)) {
        recordEnabledCall(FrameCall::CopyDescriptors, 1);
        recordEnabledCall(FrameCall::DescriptorCopies, count);
    }
    receiver->CopyDescriptorsSimple(count, destination, source, type);
}

template <typename Receiver>
void executeCommandLists(const Receiver& receiver, UINT count, ID3D12CommandList* const* lists) {
    if (enabled.load(std::memory_order_relaxed)) {
        recordEnabledCall(FrameCall::ExecuteCommandLists, 1);
        recordEnabledCall(FrameCall::CommandLists, count);
    }
    receiver->ExecuteCommandLists(count, lists);
}

template <typename Receiver>
void resourceBarrier(const Receiver& receiver, UINT count, const D3D12_RESOURCE_BARRIER* barriers) {
    if (enabled.load(std::memory_order_relaxed)) {
        recordEnabledCall(FrameCall::ResourceBarrier, 1);
        recordEnabledCall(FrameCall::BarrierEntries, count);
    }
    receiver->ResourceBarrier(count, barriers);
}

template <typename Receiver>
HRESULT createCommittedResource(const Receiver& receiver, const D3D12_HEAP_PROPERTIES* heap,
                                D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC* description,
                                D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clearValue,
                                REFIID iid, void** resource) {
    record(FrameCall::CreateCommittedResource);
    return receiver->CreateCommittedResource(heap, flags, description, state, clearValue, iid, resource);
}

template <typename Receiver, typename... Args>
void createConstantBufferView(const Receiver& receiver, Args... args) {
    record(FrameCall::DescriptorWrites);
    receiver->CreateConstantBufferView(args...);
}

template <typename Receiver, typename... Args>
void createShaderResourceView(const Receiver& receiver, Args... args) {
    record(FrameCall::DescriptorWrites);
    receiver->CreateShaderResourceView(args...);
}

template <typename Receiver, typename... Args>
void createUnorderedAccessView(const Receiver& receiver, Args... args) {
    record(FrameCall::DescriptorWrites);
    receiver->CreateUnorderedAccessView(args...);
}

template <typename Receiver, typename... Args>
void createSampler(const Receiver& receiver, Args... args) {
    record(FrameCall::DescriptorWrites);
    receiver->CreateSampler(args...);
}

template <typename Receiver, typename... Args>
void executeIndirect(const Receiver& receiver, Args... args) {
    record(FrameCall::IndirectCalls);
    receiver->ExecuteIndirect(args...);
}

template <typename Receiver>
void dispatch(Receiver* receiver, UINT x, UINT y, UINT z) {
    record(FrameCall::Dispatches);
    receiver->Dispatch(x, y, z);
}

template <typename Receiver>
void setPipelineState(Receiver* receiver, ID3D12PipelineState* state) {
    record(FrameCall::PipelineBinds);
    receiver->SetPipelineState(state);
}

template <typename Receiver>
void setDescriptorHeaps(Receiver* receiver, UINT count, ID3D12DescriptorHeap* const* heaps) {
    record(FrameCall::DescriptorHeaps);
    receiver->SetDescriptorHeaps(count, heaps);
}

template <typename Receiver, typename... Args>
void setGraphicsRootDescriptorTable(Receiver* receiver, Args... args) {
    record(FrameCall::ResourceBinds);
    receiver->SetGraphicsRootDescriptorTable(args...);
}

template <typename Receiver, typename... Args>
void setComputeRootDescriptorTable(Receiver* receiver, Args... args) {
    record(FrameCall::ResourceBinds);
    receiver->SetComputeRootDescriptorTable(args...);
}

template <typename Receiver, typename... Args>
void setGraphicsRootConstantBufferView(Receiver* receiver, Args... args) {
    record(FrameCall::ResourceBinds);
    receiver->SetGraphicsRootConstantBufferView(args...);
}

template <typename Receiver, typename... Args>
void setComputeRootConstantBufferView(Receiver* receiver, Args... args) {
    record(FrameCall::ResourceBinds);
    receiver->SetComputeRootConstantBufferView(args...);
}

}

struct GpuQueueCalibration {
    uint64_t gpu = 0;
    uint64_t qpc = 0;
    uint64_t before = 0;
    uint64_t after = 0;
    uint64_t qpcHz = 0;
};

enum class GpuDirectSubmitStatus : uint8_t { Signalled, ContextSignalFailed, QueueSignalFailed };
enum class GpuDirectSubmitKind : uint8_t { Regular, DisplayGuides, CancelDrain, PresentationCopy };

struct GpuDirectSubmission {
    uint64_t queueId;
    uint64_t queueFence;
    uint64_t contextFence;
    UINT slot;
    GpuDirectSubmitStatus status;
    GpuDirectSubmitKind kind;
    bool display;
    bool timingExpected = false;
};

inline constexpr uint32_t kGpuTimingTerrainCopyBegin = 8;
inline constexpr uint32_t kGpuTimingTerrainCopyEnd = 9;
using GpuDirectMarkers = std::array<uint64_t, kGpuTimingTerrainCopyEnd + 1>;

uint64_t allocateGpuQueueTraceId() noexcept;
bool gpuQueueTraceEnabled() noexcept;
GpuQueueCalibration calibrateGpuQueue(ID3D12CommandQueue* queue) noexcept;
void traceGpuDirectSubmit(const GpuDirectSubmission& submission, const GpuQueueCalibration& calibration) noexcept;
void traceGpuDirectTiming(uint64_t queueId, uint64_t queueFence, uint64_t gpuHz, uint32_t mask,
                          const GpuDirectMarkers& ticks, uint32_t terrainCopyBatches,
                          const GpuQueueCalibration& calibration) noexcept;
void traceGpuDirectDependency(uint64_t waitingQueue, uint64_t signalQueue, uint64_t signalFence) noexcept;
void traceGpuDirectPresent(uint64_t queueId, uint64_t queueFence, uint64_t presentQueueId,
                           uint64_t presentFence, int32_t outcome, int32_t dxgiStatus) noexcept;

void setFrameCallCounters(bool enabled);
std::optional<FrameCallAverages> collectFrameCalls();

}
