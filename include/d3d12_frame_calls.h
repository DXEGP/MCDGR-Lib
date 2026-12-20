#pragma once

#include <windows.h>
#include <d3d12.h>
#include <array>
#include <atomic>
#include <cstddef>
#include <optional>

namespace d3d12_mc {

enum class FrameCall : std::size_t {
    PushDescriptors,
    CopyDescriptors,
    ExecuteCommandLists,
    ResourceBarrier,
    CreateCommittedResource,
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
void recordEnabledCall(FrameCall call) noexcept;

inline void record(FrameCall call) noexcept {
    if (enabled.load(std::memory_order_relaxed)) recordEnabledCall(call);
}

template <typename Receiver>
void copyDescriptors(const Receiver& receiver, UINT destinationCount,
                     const D3D12_CPU_DESCRIPTOR_HANDLE* destinations, const UINT* destinationSizes,
                     UINT sourceCount, const D3D12_CPU_DESCRIPTOR_HANDLE* sources, const UINT* sourceSizes,
                     D3D12_DESCRIPTOR_HEAP_TYPE type) {
    record(FrameCall::CopyDescriptors);
    receiver->CopyDescriptors(destinationCount, destinations, destinationSizes, sourceCount,
                              sources, sourceSizes, type);
}

template <typename Receiver>
void copyDescriptorsSimple(const Receiver& receiver, UINT count, D3D12_CPU_DESCRIPTOR_HANDLE destination,
                           D3D12_CPU_DESCRIPTOR_HANDLE source, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    record(FrameCall::CopyDescriptors);
    receiver->CopyDescriptorsSimple(count, destination, source, type);
}

template <typename Receiver>
void executeCommandLists(const Receiver& receiver, UINT count, ID3D12CommandList* const* lists) {
    record(FrameCall::ExecuteCommandLists);
    receiver->ExecuteCommandLists(count, lists);
}

template <typename Receiver>
void resourceBarrier(const Receiver& receiver, UINT count, const D3D12_RESOURCE_BARRIER* barriers) {
    record(FrameCall::ResourceBarrier);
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

}

void setFrameCallCounters(bool enabled);
std::optional<FrameCallAverages> collectFrameCalls();

}