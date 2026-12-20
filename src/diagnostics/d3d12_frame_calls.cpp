#include "d3d12_frame_calls.h"

#include <cstdint>
#include <mutex>

namespace d3d12_mc {
namespace {

constexpr auto callCount = static_cast<std::size_t>(FrameCall::Count);
constexpr unsigned shardCount = 32;
constexpr std::size_t cacheLineBytes = 64;

struct alignas(cacheLineBytes) CallShard {
    std::array<std::atomic<uint64_t>, cacheLineBytes / sizeof(std::atomic<uint64_t>)> values{};
};

static_assert(callCount <= std::tuple_size_v<decltype(CallShard::values)>);

std::array<CallShard, shardCount> callShards{};
std::atomic<unsigned> nextShard{0};
std::mutex sampleMutex;
std::array<uint64_t, callCount> totals{};
unsigned samples = 0;
bool started = false;

}

namespace frame_calls {

std::atomic_bool enabled{false};

void recordEnabledCall(FrameCall call) noexcept {
    thread_local const unsigned shard = nextShard.fetch_add(1, std::memory_order_relaxed) % shardCount;
    callShards[shard].values[static_cast<std::size_t>(call)].fetch_add(1, std::memory_order_relaxed);
}

}

void setFrameCallCounters(bool enabled) {
    const std::lock_guard lock(sampleMutex);
    if (frame_calls::enabled.exchange(enabled, std::memory_order_relaxed) == enabled) return;
    totals.fill(0);
    samples = 0;
    started = false;
}

std::optional<FrameCallAverages> collectFrameCalls() {
    if (!frame_calls::enabled.load(std::memory_order_relaxed)) return std::nullopt;
    const std::lock_guard lock(sampleMutex);
    if (!frame_calls::enabled.load(std::memory_order_relaxed)) return std::nullopt;
    for (auto& shard : callShards) {
        for (std::size_t index = 0; index < callCount; ++index) {
            auto& pending = shard.values[index];
            if (pending.load(std::memory_order_relaxed) == 0) continue;
            const auto value = pending.exchange(0, std::memory_order_relaxed);
            if (started) totals[index] += value;
        }
    }
    if (!started) {
        started = true;
        return std::nullopt;
    }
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