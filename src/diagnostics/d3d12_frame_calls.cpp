#include "d3d12_frame_calls.h"

#include <TraceLoggingProvider.h>
#include <cstdint>
#include <mutex>

#pragma comment(lib, "advapi32.lib")

namespace d3d12_mc {
namespace {

TRACELOGGING_DEFINE_PROVIDER(frameWorkProvider, "DXEGP.D3D12.FrameWork",
    (0x0f06ed60, 0x458d, 0x4070, 0x9e, 0x57, 0xc8, 0x71, 0xa5, 0xfa, 0x2d, 0x4c));

class FrameWorkTrace {
public:
    FrameWorkTrace() noexcept : registered(TraceLoggingRegister(frameWorkProvider) == ERROR_SUCCESS) {}
    ~FrameWorkTrace() { if (registered) TraceLoggingUnregister(frameWorkProvider); }
    FrameWorkTrace(const FrameWorkTrace&) = delete;
    FrameWorkTrace& operator=(const FrameWorkTrace&) = delete;

    const bool registered;
};

constexpr auto callCount = static_cast<std::size_t>(FrameCall::Count);
constexpr unsigned shardCount = 32;
constexpr std::size_t cacheLineBytes = 64;
constexpr auto countersPerLine = cacheLineBytes / sizeof(std::atomic<uint64_t>);
constexpr auto paddedCount = ((callCount + countersPerLine - 1) / countersPerLine) * countersPerLine;

struct alignas(cacheLineBytes) CallShard {
    CallShard() noexcept = default;
    CallShard(const CallShard&) = delete;
    CallShard& operator=(const CallShard&) = delete;
    std::array<std::atomic<uint64_t>, paddedCount> values{};
};

std::array<CallShard, shardCount> callShards{};
std::atomic<unsigned> nextShard{0};
std::mutex sampleMutex;
std::array<uint64_t, callCount> totals{};
unsigned samples = 0;
bool started = false;
uint64_t presentOrdinal = 0;
constexpr uint64_t gpuQueueTraceKeyword = 0x2;
std::atomic<uint64_t> nextGpuQueueTraceId{1};

void traceFrameWork(const std::array<uint64_t, callCount>& interval, uint64_t ordinal) noexcept {
    const auto value = [&](FrameCall call) { return interval[static_cast<std::size_t>(call)]; };
#define DXEGP_FRAME_METRIC(name) TraceLoggingUInt64(value(FrameCall::name), #name)
    TraceLoggingWrite(frameWorkProvider, "FrameWork", TraceLoggingUInt64(ordinal, "PresentOrdinal"),
        DXEGP_FRAME_METRIC(PushDescriptors), DXEGP_FRAME_METRIC(CopyDescriptors),
        DXEGP_FRAME_METRIC(ExecuteCommandLists), DXEGP_FRAME_METRIC(ResourceBarrier),
        DXEGP_FRAME_METRIC(CreateCommittedResource), DXEGP_FRAME_METRIC(CommandLists),
        DXEGP_FRAME_METRIC(BarrierEntries), DXEGP_FRAME_METRIC(RenderPasses), DXEGP_FRAME_METRIC(Draws),
        DXEGP_FRAME_METRIC(Dispatches), DXEGP_FRAME_METRIC(IndirectCalls), DXEGP_FRAME_METRIC(PipelineBinds),
        DXEGP_FRAME_METRIC(PipelineRetains), DXEGP_FRAME_METRIC(PipelineReleases), DXEGP_FRAME_METRIC(ResourceBinds),
        DXEGP_FRAME_METRIC(DescriptorWrites), DXEGP_FRAME_METRIC(DescriptorCopies), DXEGP_FRAME_METRIC(DescriptorHeaps),
        DXEGP_FRAME_METRIC(TransientDescriptorSlots), DXEGP_FRAME_METRIC(ReplayCalls), DXEGP_FRAME_METRIC(ReplayBytes),
        DXEGP_FRAME_METRIC(ReplayNanos), DXEGP_FRAME_METRIC(SubmitNanos), DXEGP_FRAME_METRIC(SubmitLockNanos),
        DXEGP_FRAME_METRIC(SubmitWaitNanos), DXEGP_FRAME_METRIC(QueueFenceWaitNanos),
        DXEGP_FRAME_METRIC(ContextFenceWaitNanos), DXEGP_FRAME_METRIC(AcquireNanos),
        DXEGP_FRAME_METRIC(PendingPresentWaitNanos), DXEGP_FRAME_METRIC(SettlePresentWaitNanos),
        DXEGP_FRAME_METRIC(PresentNanos), DXEGP_FRAME_METRIC(HybridPresentNanos),
        DXEGP_FRAME_METRIC(HybridThrottleNanos), DXEGP_FRAME_METRIC(HybridQueueWaits), DXEGP_FRAME_METRIC(DrawRunBatches),
        DXEGP_FRAME_METRIC(BeginCommandListNanos), DXEGP_FRAME_METRIC(BeginRenderPassNanos),
        DXEGP_FRAME_METRIC(AcquireSameAdapterFenceNanos), DXEGP_FRAME_METRIC(AcquireHybridFenceNanos),
        DXEGP_FRAME_METRIC(CopyUploadBufferBytes), DXEGP_FRAME_METRIC(CopyUploadBufferRegions),
        DXEGP_FRAME_METRIC(CopyDeviceBufferBytes), DXEGP_FRAME_METRIC(CopyDeviceBufferRegions),
        DXEGP_FRAME_METRIC(CopyReadbackBufferBytes), DXEGP_FRAME_METRIC(CopyReadbackBufferRegions),
        DXEGP_FRAME_METRIC(CopyFromUploadBufferToTexture), DXEGP_FRAME_METRIC(CopyFromDeviceBufferToTexture),
        DXEGP_FRAME_METRIC(CopyTextureToReadback), DXEGP_FRAME_METRIC(CopyTextureToDeviceBuffer),
        DXEGP_FRAME_METRIC(CopyTextureToTexture), DXEGP_FRAME_METRIC(DisplayCopyBytes),
        DXEGP_FRAME_METRIC(HybridCopyBytes), DXEGP_FRAME_METRIC(PersistentBatchHits),
        DXEGP_FRAME_METRIC(PersistentBatchMisses), DXEGP_FRAME_METRIC(PersistentBatchValidatedRows),
        DXEGP_FRAME_METRIC(PersistentBatchUploadedBytes));
#undef DXEGP_FRAME_METRIC
}

}

namespace frame_calls {

std::atomic_bool enabled{false};

void recordEnabledCall(FrameCall call, std::uint64_t amount) noexcept {
    thread_local const unsigned shard = nextShard.fetch_add(1, std::memory_order_relaxed) % shardCount;
    callShards[shard].values[static_cast<std::size_t>(call)].fetch_add(amount, std::memory_order_relaxed);
}

}

uint64_t allocateGpuQueueTraceId() noexcept {
    auto next = nextGpuQueueTraceId.load(std::memory_order_relaxed);
    while (next != UINT64_MAX) {
        if (nextGpuQueueTraceId.compare_exchange_weak(next, next + 1, std::memory_order_relaxed)) return next;
    }
    return 0;
}

bool gpuQueueTraceEnabled() noexcept {
    return frame_calls::enabled.load(std::memory_order_relaxed) &&
           TraceLoggingProviderEnabled(frameWorkProvider, 0, gpuQueueTraceKeyword);
}

GpuQueueCalibration calibrateGpuQueue(ID3D12CommandQueue* queue) noexcept {
    GpuQueueCalibration sample{};
    static const uint64_t qpcHz = [] {
        LARGE_INTEGER hz{};
        return QueryPerformanceFrequency(&hz) && hz.QuadPart > 0 ? static_cast<uint64_t>(hz.QuadPart) : uint64_t{0};
    }();
    if (!qpcHz) return sample;
    LARGE_INTEGER before{}, after{};
    if (!QueryPerformanceCounter(&before)) return sample;
    const HRESULT hr = queue->GetClockCalibration(&sample.gpu, &sample.qpc);
    if (!QueryPerformanceCounter(&after)) return {};
    sample.before = static_cast<uint64_t>(before.QuadPart);
    sample.after = static_cast<uint64_t>(after.QuadPart);
    sample.qpcHz = qpcHz;
    if (FAILED(hr)) {
        sample.gpu = 0;
        sample.qpc = 0;
    }
    return sample;
}

#define DXEGP_GPU_CALIBRATION(sample) TraceLoggingUInt64(sample.gpu, "CalibrationGpu"), \
    TraceLoggingUInt64(sample.qpc, "CalibrationQpc"), TraceLoggingUInt64(sample.before, "QpcBefore"), \
    TraceLoggingUInt64(sample.after, "QpcAfter"), TraceLoggingUInt64(sample.qpcHz, "QpcHz")

void traceGpuDirectSubmit(const GpuDirectSubmission& submission, const GpuQueueCalibration& calibration) noexcept {
    const auto& [queueId, queueFence, contextFence, slot, status, kind, display, timingExpected] = submission;
    TraceLoggingWrite(frameWorkProvider, "GpuDirectSubmit", TraceLoggingKeyword(gpuQueueTraceKeyword),
        TraceLoggingUInt64(queueId, "QueueId"), TraceLoggingUInt64(queueFence, "QueueFence"),
        TraceLoggingUInt64(contextFence, "ContextFence"), TraceLoggingUInt32(slot, "Slot"),
        TraceLoggingUInt8(static_cast<uint8_t>(status), "Status"),
        TraceLoggingUInt8(static_cast<uint8_t>(kind), "SubmissionKind"),
        TraceLoggingUInt8(static_cast<uint8_t>(display), "DisplayBlit"),
        TraceLoggingUInt8(static_cast<uint8_t>(timingExpected), "TimingExpected"),
        DXEGP_GPU_CALIBRATION(calibration));
}

void traceGpuDirectTiming(uint64_t queueId, uint64_t queueFence, uint64_t gpuHz, uint32_t mask,
                          const GpuDirectMarkers& ticks, uint32_t terrainCopyBatches,
                          const GpuQueueCalibration& calibration) noexcept {
    TraceLoggingWrite(frameWorkProvider, "GpuDirectTiming", TraceLoggingKeyword(gpuQueueTraceKeyword),
        TraceLoggingUInt64(queueId, "QueueId"), TraceLoggingUInt64(queueFence, "QueueFence"),
        TraceLoggingUInt64(gpuHz, "GpuHz"), TraceLoggingUInt32(mask, "RecordedMask"),
        TraceLoggingUInt64(ticks[0], "Tick0"), TraceLoggingUInt64(ticks[1], "Tick1"),
        TraceLoggingUInt64(ticks[2], "Tick2"), TraceLoggingUInt64(ticks[3], "Tick3"),
        TraceLoggingUInt64(ticks[4], "Tick4"), TraceLoggingUInt64(ticks[5], "Tick5"),
        TraceLoggingUInt64(ticks[6], "Tick6"), TraceLoggingUInt64(ticks[7], "Tick7"),
        TraceLoggingUInt64(ticks[kGpuTimingTerrainCopyBegin], "TerrainCopyBegin"),
        TraceLoggingUInt64(ticks[kGpuTimingTerrainCopyEnd], "TerrainCopyEnd"),
        TraceLoggingUInt32(terrainCopyBatches, "TerrainCopyBatches"),
        DXEGP_GPU_CALIBRATION(calibration));
}
#undef DXEGP_GPU_CALIBRATION

void traceGpuDirectDependency(uint64_t waitingQueue, uint64_t signalQueue, uint64_t signalFence) noexcept {
    if (!waitingQueue || !signalQueue) return;
    TraceLoggingWrite(frameWorkProvider, "GpuDirectDependency", TraceLoggingKeyword(gpuQueueTraceKeyword),
        TraceLoggingUInt64(waitingQueue, "WaitingQueueId"), TraceLoggingUInt64(signalQueue, "SignalQueueId"),
        TraceLoggingUInt64(signalFence, "SignalQueueFence"));
}

void traceGpuDirectPresent(uint64_t queueId, uint64_t queueFence, uint64_t presentQueueId,
                           uint64_t presentFence, int32_t outcome, int32_t dxgiStatus) noexcept {
    TraceLoggingWrite(frameWorkProvider, "GpuDirectPresent", TraceLoggingKeyword(gpuQueueTraceKeyword),
        TraceLoggingUInt64(queueId, "QueueId"), TraceLoggingUInt64(queueFence, "QueueFence"),
        TraceLoggingUInt64(presentQueueId, "PresentQueueId"), TraceLoggingUInt64(presentFence, "PresentQueueFence"),
        TraceLoggingInt32(outcome, "Outcome"), TraceLoggingInt32(dxgiStatus, "DxgiStatus"));
}

void setFrameCallCounters(bool enabled) {
    const std::lock_guard lock(sampleMutex);
    if (frame_calls::enabled.exchange(enabled, std::memory_order_relaxed) == enabled) return;
    if (enabled) {
        // Registration stays valid until DLL unload. Average counters still work without ETW.
        static const FrameWorkTrace trace;
    }
    totals.fill(0);
    samples = 0;
    started = false;
}

std::optional<FrameCallAverages> collectFrameCalls() {
    if (!frame_calls::enabled.load(std::memory_order_relaxed)) return std::nullopt;
    const std::lock_guard lock(sampleMutex);
    if (!frame_calls::enabled.load(std::memory_order_relaxed)) return std::nullopt;
    const auto ordinal = ++presentOrdinal;
    std::array<uint64_t, callCount> interval{};
    for (auto& shard : callShards) {
        for (std::size_t index = 0; index < callCount; ++index) {
            auto& pending = shard.values[index];
            if (pending.load(std::memory_order_relaxed) == 0) continue;
            const auto value = pending.exchange(0, std::memory_order_relaxed);
            if (started) interval[index] += value;
        }
    }
    if (!started) {
        started = true;
        return std::nullopt;
    }
    // This samples process-wide work between successful Present calls, including work for discarded frames.
    if (TraceLoggingProviderEnabled(frameWorkProvider, 0, 0)) traceFrameWork(interval, ordinal);
    for (std::size_t index = 0; index < callCount; ++index) totals[index] += interval[index];
    if (++samples != FrameCallAverages::sampleCount) return std::nullopt;

    FrameCallAverages result;
    for (std::size_t index = 0; index < callCount; ++index) {
        result.values[index] = static_cast<double>(totals[index]) / FrameCallAverages::sampleCount;
    }
    totals.fill(0);
    samples = 0;
    return result;
}

}
