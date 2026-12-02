module;

#include "_d3d12_module_prelude.h"

export module mcdr.d3d12.descriptor_allocator;

export namespace d3d12_mc {

using Microsoft::WRL::ComPtr;

class SegmentedDescriptorAllocator {
public:
    SegmentedDescriptorAllocator(ID3D12Device* device, D3D12_DESCRIPTOR_HEAP_TYPE type, bool shaderVisible,
                                 UINT sections, UINT descriptorsPerSection, UINT workerCount = 1);

    SegmentedDescriptorAllocator(const SegmentedDescriptorAllocator&) = delete;
    SegmentedDescriptorAllocator& operator=(const SegmentedDescriptorAllocator&) = delete;
    SegmentedDescriptorAllocator(SegmentedDescriptorAllocator&&) = delete;
    SegmentedDescriptorAllocator& operator=(SegmentedDescriptorAllocator&&) = delete;

    bool valid() const { return m_heap != nullptr; }

    UINT sectionCount() const { return m_sections; }
    UINT descriptorsPerSection() const { return m_descriptorsPerSection; }
    UINT workerCount() const { return m_workerCount; }
    UINT inFlightFrames() const { return m_workerCount ? m_sections / m_workerCount : 0; }
    UINT increment() const { return m_inc; }
    bool shaderVisible() const { return m_gpuStart.ptr != 0; }
    ID3D12DescriptorHeap* heap() const { return m_heap.Get(); }

    UINT sectionFor(UINT frameIndex, UINT workerIndex) const;

    D3D12_CPU_DESCRIPTOR_HANDLE cpuStartFor(UINT section) const;
    D3D12_GPU_DESCRIPTOR_HANDLE gpuStartFor(UINT section) const;

    UINT allocSlot(UINT section);

    void freeSlot(UINT section, UINT index);

    void resetSection(UINT section);
    void reset();

private:
    // Every member is 8 bytes wide: a 32-bit counter next to mutex/freeList would leave
    // a hole that /Wall reports as C4820, and the implicit copy/move would be reported
    // as deleted (C4625/C4626/C5026/C5027).
    struct Section {
        Section() = default;

        std::mutex mutex;
        std::atomic<UINT64> next{0};
        std::vector<UINT> freeList;

        Section(const Section&) = delete;
        Section& operator=(const Section&) = delete;
        Section(Section&&) = delete;
        Section& operator=(Section&&) = delete;
    };

    ComPtr<ID3D12DescriptorHeap> m_heap;
    D3D12_CPU_DESCRIPTOR_HANDLE m_cpuStart{};
    D3D12_GPU_DESCRIPTOR_HANDLE m_gpuStart{};
    UINT m_inc = 0;
    UINT m_sections = 0;
    UINT m_descriptorsPerSection = 0;
    UINT m_workerCount = 1;
    std::unique_ptr<Section[]> m_sectionsState;
};

}
