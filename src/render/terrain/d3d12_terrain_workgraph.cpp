module;

#include "_d3d12_module_prelude.h"
#include "d3d12_frame_calls.h"
#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <utility>

module mcdr.d3d12.mesh;

import mcdr.d3d12.workgraph;
import mcdr.render.vanilla;
import mcdr.d3d12.device;

namespace d3d12_mc {
namespace {

thread_local std::vector<vanilla::PassResourceUse> terrainDrawDeclarationsScratch;

constexpr uint32_t maxTerrainUniforms = 28;
constexpr uint32_t maxGraphRootBindings = 32;
constexpr uint32_t pageGraphBindingCount = 3;
constexpr uint32_t meshletsPerIndirectSlot = 4194304u;
constexpr uint32_t meshletsPerLayerCommand = 4194048u;
constexpr uint32_t terrainPageTableSpace = 1;
constexpr uint32_t terrainLayerCountBytes = sizeof(uint32_t);
constexpr uint32_t depthReductionTile = 8;
constexpr uint32_t depthLevelsPerDispatch = 4;
constexpr uint32_t legacyDepthRootConstants = 8;
constexpr uint32_t depthRootConstants = legacyDepthRootConstants + 1;
constexpr uint32_t terrainEntriesPerGroup = 64;
constexpr uint64_t terrainSectionBytes = 40;
constexpr uint64_t terrainRegionBytes = 32;
constexpr uint64_t terrainMembershipBytes = 8;

struct alignas(16) TerrainPageEntryRecord {
    uint32_t gridX, gridY, gridZ, sectionCount, meshletCapacity, pageIndex;
    uint32_t firstSection = 0;
    uint32_t regionCount = 0;
};

static_assert(sizeof(TerrainPageEntryRecord) == 32);
constexpr uint32_t singlePageRecordBytes = offsetof(TerrainPageEntryRecord, meshletCapacity);

struct TerrainPageMetadata {
    std::array<uint32_t, 4> indices{};
    std::array<uint32_t, 4> offsets{};
    std::array<uint32_t, 4> lengths{};
    uint32_t sectionCount = 0;
    uint32_t meshletCapacity = 0;
};

static_assert(sizeof(TerrainPageMetadata) == 56);

struct TerrainLayerPageMetadata {
    TerrainPageMetadata page;
    uint32_t vertexSrv = 0;
    uint32_t vertexOffset = 0;
    uint32_t vertexBytes = 0;
    uint32_t visibleSrv = 0;
};

static_assert(sizeof(TerrainLayerPageMetadata) == 72);

constexpr uint64_t terrainAllocationBytes(uint64_t bytes) {
    constexpr uint64_t alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    return (bytes + alignment - 1) / alignment * alignment;
}

struct TerrainMetadataUpload {
    ComPtr<ID3D12Resource> buffer;
    uint64_t capacityBytes = 0;
    void* pages = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS address = 0;

    TerrainMetadataUpload() = default;
    TerrainMetadataUpload(const TerrainMetadataUpload&) = delete;
    TerrainMetadataUpload& operator=(const TerrainMetadataUpload&) = delete;
    mcdr::Result<void> ensureCapacity(ID3D12Device* device, uint64_t bytes);

    ~TerrainMetadataUpload() {
        if (pages) buffer->Unmap(0, nullptr);
    }
};

bool usesLayerRecords(TerrainEntryRecords records) {
    return records == TerrainEntryRecords::PageTable || records == TerrainEntryRecords::DirectHeap ||
           records == TerrainEntryRecords::DirectHeapLayer;
}

struct TerrainVertexRange {
    Dx12Object* object = nullptr;
    uint64_t generation = 0;
    uint64_t descriptorGeneration = 0;
    uint32_t index = 0;
    uint32_t offset = 0;
    uint32_t bytes = 0;
    bool operator==(const TerrainVertexRange&) const = default;
};

mcdr::Result<TerrainVertexRange> terrainVertexRange(void* buffer, uint64_t offset, uint64_t bytes) {
    auto* vertex = static_cast<Dx12Object*>(buffer);
    if (!vertex || vertex->kind != Dx12Object::Kind::Buffer || !vertex->resource ||
        !vertex->terrainRawSrv.lease || vertex->heapType == D3D12_HEAP_TYPE_READBACK ||
        vertex->size < 4 || offset > static_cast<uint64_t>(vertex->size) || bytes < 4 ||
        bytes > static_cast<uint64_t>(vertex->size) - offset || offset > UINT32_MAX ||
        bytes > UINT32_MAX - offset || (offset | bytes) % 4u != 0)
        return mcdr::err("terrain.prepare", "Invalid terrain vertex descriptor or byte range");
    return TerrainVertexRange{vertex, vertex->generation, vertex->terrainRawSrv.generation,
                              vertex->terrainRawSrv.index, static_cast<uint32_t>(offset),
                              static_cast<uint32_t>(bytes)};
}

struct TerrainBatch {
    ComPtr<ID3D12Resource> visible;
    ComPtr<ID3D12Resource> arguments;
    uint64_t visibleBytes = 0;
    uint64_t argumentBytes = 0;
    TerrainDescriptor visibleUav;
    TerrainDescriptor visibleSrv;
    D3D12_GPU_VIRTUAL_ADDRESS visibleAddress = 0;
    D3D12_GPU_VIRTUAL_ADDRESS argumentAddress = 0;
    D3D12_GPU_VIRTUAL_ADDRESS atlasAddress = 0;
    D3D12_GPU_VIRTUAL_ADDRESS globalsAddress = 0;
    uint32_t slots = 0;
    ID3D12Fence* fence = nullptr;
    uint64_t serial = 0;
    uint64_t resourceVersion = 0;
    std::shared_ptr<const void> recordingIdentity;
    Dx12Object* globalsObject = nullptr;
    Dx12Object* atlasObject = nullptr;
};

struct TerrainDepthLayout {
    uint64_t generation = 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    uint64_t bytes = 0;
};

struct TerrainDepthPyramid {
    ComPtr<ID3D12Resource> buffer;
    D3D12_GPU_VIRTUAL_ADDRESS address = 0;
    uint64_t bytes = 0;
    ID3D12Resource* depth = nullptr;
};

struct TerrainRecordingLease {
    std::vector<std::shared_ptr<TerrainBatch>> batches;
    std::vector<TerrainVertexRange> vertices;
    std::weak_ptr<TerrainDepthPyramid> depth;
    uint64_t depthScope = 0;
    TerrainMetadataUpload metadata;
    ComPtr<ID3D12Resource> arguments;
    D3D12_GPU_VIRTUAL_ADDRESS argumentAddress = 0;
    uint64_t reservedCommandBytes = 0;
    uint32_t commandCount = 0;
    std::shared_ptr<const void> recordingIdentity;
};

struct TerrainLayerDraw {
    std::shared_ptr<TerrainRecordingLease> outputs;
    std::shared_ptr<const void> recordingIdentity;
    ID3D12Fence* fence = nullptr;
    uint64_t serial = 0;
    uint64_t resourceVersion = 0;
    Dx12Object* globalsObject = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS globalsAddress = 0;
};

struct TerrainVisibilitySource {
    std::shared_ptr<TerrainRecordingLease> outputs;
    ComPtr<ID3D12Fence> fence;
    std::shared_ptr<const std::atomic<bool>> discarded;
    uint64_t serial = 0;
    uint64_t scope = 0;
};

struct TerrainPrepareScratch {
    std::vector<vanilla::PassResourceUse> declarations;
    std::vector<TerrainPageEntryRecord> records;
    std::vector<D3D12_RESOURCE_BARRIER> initializationBarriers;
    std::vector<TerrainLayerPageMetadata> layerPages;
};

thread_local TerrainPrepareScratch terrainPrepareScratch;

struct TerrainProgram {
    struct IndirectSignature {
        ComPtr<ID3D12RootSignature> root;
        ComPtr<ID3D12CommandSignature> signature;
        UINT baseParameter;
    };

    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> initialize;
    ComPtr<ID3D12PipelineState> finalize;
    ComPtr<ID3D12RootSignature> depthRoot;
    ComPtr<ID3D12PipelineState> reduceDepth;
    std::vector<std::byte> reductionCode;
    TerrainDepthLayout depthLayout;
    std::vector<std::shared_ptr<TerrainDepthPyramid>> depthPool;
    std::vector<std::shared_ptr<TerrainRecordingLease>> recordingPool;
    TerrainVisibilitySource visibility;
    void* graph = nullptr;
    uint32_t uniformCount = 0;
    uint32_t batchCapacity = 1;
    uint32_t recordBytes = singlePageRecordBytes;
    TerrainEntryRecords entryRecords = TerrainEntryRecords::SinglePage;
    uint32_t instanceStride = 32;
    TerrainCandidateLayout candidateLayout = TerrainCandidateLayout::Sections;
    uint64_t budget = 0;
    uint64_t allocated = 0;
    uint64_t depthBytes = 0;
    std::vector<std::shared_ptr<TerrainBatch>> batches;
    std::vector<IndirectSignature> signatures;

    uint64_t globalsMinBytes() const noexcept {
        return reduceDepth || candidateLayout == TerrainCandidateLayout::ResidentRegions ? 48ull : 32ull;
    }

    ~TerrainProgram() { mcdr::workgraph::destroyProgram(graph); }
};

struct TerrainOcclusionSource {
    std::weak_ptr<const void> recording;
    std::weak_ptr<TerrainProgram> producer;
    std::weak_ptr<TerrainDepthPyramid> pyramid;
    uint64_t epoch = 0;
};

thread_local TerrainOcclusionSource lastOcclusion;

struct TerrainProgramHandle {
    std::shared_ptr<TerrainProgram> program;
};

struct TerrainBatchHandle {
    std::shared_ptr<TerrainProgram> program;
    std::shared_ptr<TerrainBatch> batch;
    TerrainLayerDraw layer;
};

class TerrainBatchHandles {
public:
    static bool belongsToRecordingThread(void* opaque) {
        return (reinterpret_cast<uintptr_t>(opaque) >> ownerShift) != 0;
    }

    mcdr::Result<void> publish(const std::shared_ptr<TerrainProgram>& program,
                               const std::vector<std::shared_ptr<TerrainBatch>>& batches,
                               void** handles, uintptr_t owner = 0,
                               const TerrainLayerDraw& layer = {}) {
        const size_t count = layer.outputs ? 1 : batches.size();
        const size_t following = slots.size() + count - std::min(count, freeCount);
        if (following > slotCount) {
            return mcdr::err("terrain.prepare", "Terrain batch handle slots exhausted");
        }
        const size_t previous = slots.size();
        slots.resize(following);
        for (size_t page = 0, next = previous; page < count; ++page) {
            const uint32_t index = freeHead == noSlot ? static_cast<uint32_t>(next++) : freeHead;
            auto& slot = slots[index];
            if (freeHead != noSlot) {
                freeHead = slot.nextFree;
                --freeCount;
            }
            slot.handle = {program, layer.outputs ? nullptr : batches[page], layer};
            const uintptr_t token = (owner << ownerShift) | (slot.generation << slotBits) | index;
            handles[page] = reinterpret_cast<void*>(token);
        }
        return {};
    }

    std::optional<TerrainBatchHandle> lookup(void* opaque, uintptr_t owner = 0) {
        const auto* slot = find(opaque, owner);
        if (!slot) return std::nullopt;
        return slot->handle;
    }

    TerrainBatchHandle release(void* opaque, uintptr_t owner = 0) {
        auto* slot = find(opaque, owner);
        if (!slot) return {};
        auto released = std::exchange(slot->handle, {});
        if (slot->generation < maxGeneration) {
            ++slot->generation;
            slot->nextFree = freeHead;
            freeHead = static_cast<uint32_t>(slot - slots.data());
            ++freeCount;
        }
        return released;
    }

    static constexpr uint32_t ownerShift = sizeof(uintptr_t) == 8 ? 40u : 29u;

    static uintptr_t reserveRecordingThreadOwner() {
        constexpr uintptr_t maximum = (uintptr_t{1} << (tokenBits - ownerShift)) - 1u;
        uintptr_t owner = nextOwner.load(std::memory_order_relaxed);
        while (owner <= maximum) {
            if (nextOwner.compare_exchange_weak(owner, owner + 1u, std::memory_order_relaxed)) return owner;
        }
        return 0;
    }

private:
    static constexpr uint32_t slotBits = sizeof(uintptr_t) == 8 ? 18u : 16u;
    static constexpr uint32_t tokenBits = sizeof(uintptr_t) == 8 ? 47u : 32u;
    static constexpr uint32_t slotCount = 1u << slotBits;
    static constexpr uint32_t noSlot = UINT32_MAX;
    static constexpr uintptr_t maxGeneration = (uintptr_t{1} << (ownerShift - slotBits)) - 1u;
    static inline std::atomic<uintptr_t> nextOwner{1};

    struct Slot {
        TerrainBatchHandle handle;
        uintptr_t generation = 1;
        uint32_t nextFree = noSlot;
    };

    Slot* find(void* opaque, uintptr_t owner) {
        const auto token = reinterpret_cast<uintptr_t>(opaque);
        if ((token >> ownerShift) != owner) return nullptr;
        const auto index = token & (slotCount - 1u);
        if (index >= slots.size()) return nullptr;
        auto& slot = slots[index];
        if (!slot.handle.program || slot.generation != ((token >> slotBits) & maxGeneration)) return nullptr;
        return &slot;
    }

    std::vector<Slot> slots;
    uint32_t freeHead = noSlot;
    size_t freeCount = 0;
};

thread_local TerrainBatchHandles recordingThreadTerrainBatches;
thread_local uintptr_t terrainBatchOwner = 0;
std::mutex legacyTerrainBatchMutex;
TerrainBatchHandles legacyTerrainBatches;

std::optional<TerrainBatchHandle> lookupTerrainBatch(void* opaque) {
    if (TerrainBatchHandles::belongsToRecordingThread(opaque)) {
        if (!terrainBatchOwner) return std::nullopt;
        return recordingThreadTerrainBatches.lookup(opaque, terrainBatchOwner);
    }
    const std::scoped_lock lock(legacyTerrainBatchMutex);
    return legacyTerrainBatches.lookup(opaque);
}

mcdr::Result<ComPtr<ID3D12Resource>> terrainBuffer(ID3D12Device* device, uint64_t bytes) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC description{};
    description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    description.Width = bytes;
    description.Height = 1;
    description.DepthOrArraySize = 1;
    description.MipLevels = 1;
    description.SampleDesc.Count = 1;
    description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    description.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ComPtr<ID3D12Resource> resource;
    const HRESULT result = frame_calls::createCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE,
                                                                &description, D3D12_RESOURCE_STATE_COMMON,
                                                                nullptr,
                                                                IID_PPV_ARGS(&resource));
    if (FAILED(result)) return mcdr::err("terrain.allocate", "Terrain output allocation failed");
    return resource;
}

void terrainUavBarrier(CommandContext& context, ID3D12Resource* resource) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    barrier.UAV.pResource = resource;
    frame_calls::resourceBarrier(context.commandList, 1, &barrier);
}

mcdr::Result<std::shared_ptr<TerrainDepthPyramid>> recordDepthPyramid(
    CommandContext& ctx, const std::shared_ptr<TerrainProgram>& owner, uint64_t scope) {
    auto& program = *owner;
    auto* depth = ctx.activeDepthTarget;
    if (!scope || !depth || depth->dxgiFormat != DXGI_FORMAT_D32_FLOAT || !ctx.inRenderPass || !ctx.
        graphicsDrawState.viewportValid)
        return nullptr;
    // Texture storage is immutable for a handle generation. Cache the layout, never the depth contents.
    const uint64_t depthBudget = program.budget / 4;
    if (!depth->generation || program.depthLayout.generation != depth->generation) {
        const auto desc = depth->resource->GetDesc();
        if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1 ||
            desc.DepthOrArraySize != 1 || desc.MipLevels != 1 || !desc.Width || !desc.Height ||
            desc.Width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || desc.Height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)
            return nullptr;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        program.device->GetCopyableFootprints(&desc, 0, 1, 512, &footprint, nullptr, nullptr, nullptr);
        const auto& image = footprint.Footprint;
        if (footprint.Offset != 512 || image.Width != desc.Width || image.Height != desc.Height ||
            image.RowPitch < desc.Width * 4ull) return nullptr;
        uint64_t bytes = footprint.Offset + static_cast<uint64_t>(image.RowPitch) * image.Height;
        for (UINT w = image.Width, h = image.Height;;) {
            w = (w + 1) / 2;
            h = (h + 1) / 2;
            bytes += static_cast<uint64_t>(w) * h * 4;
            if (w == 1 && h == 1) break;
        }
        if (bytes > UINT_MAX || bytes > depthBudget) return nullptr;
        program.depthLayout = {depth->generation, footprint, bytes};
    }
    const auto& footprint = program.depthLayout.footprint;
    const auto& image = footprint.Footprint;
    const UINT width = image.Width, height = image.Height, pitch = image.RowPitch;
    const auto bytes = program.depthLayout.bytes;
    const auto& vp = ctx.graphicsDrawState.viewport;
    if (vp.TopLeftX != 0 || vp.TopLeftY != 0 || vp.Width != static_cast<float>(width) ||
        vp.Height != static_cast<float>(height) || vp.MinDepth != 0 || vp.MaxDepth != 1) return nullptr;
    // Pages in one layer must see its original depth, even after an intervening clear.
    for (const auto& lease : program.recordingPool) {
        if (lease->depthScope != scope || lease->recordingIdentity != ctx.recordingIdentity) continue;
        if (auto frozen = lease->depth.lock(); frozen && frozen->depth == depth->resource.Get()) return frozen;
    }
    const auto epoch = program.entryRecords == TerrainEntryRecords::DirectHeapLayer
                         ? terrainOcclusionEpoch(&ctx) : 0;
    if (epoch && epoch == lastOcclusion.epoch && lastOcclusion.recording.lock() == ctx.recordingIdentity) {
        const auto producer = lastOcclusion.producer.lock();
        auto pyramid = lastOcclusion.pyramid.lock();
        if (producer && pyramid && pyramid->depth == depth->resource.Get() &&
            producer->reductionCode == program.reductionCode) return pyramid;
    }
    std::shared_ptr<TerrainDepthPyramid> target;
    for (auto& item : program.depthPool)
        if (item.use_count() == 1 && item->bytes >= bytes) {
            target = item;
            break;
        }
    if (!target) {
        std::erase_if(program.depthPool, [&](const auto& item) {
            if (item.use_count() != 1) return false;
            program.depthBytes -= item->bytes;
            return true;
        });
        if (program.depthBytes > depthBudget - bytes) return nullptr;
        auto resource = terrainBuffer(program.device.Get(), bytes);
        if (!resource) return std::unexpected(resource.error());
        target = std::make_shared<TerrainDepthPyramid>();
        target->buffer = std::move(*resource);
        target->address = target->buffer->GetGPUVirtualAddress();
        target->bytes = bytes;
        program.depthPool.push_back(target);
        program.depthBytes += bytes;
    }
    ctx.recordingLeases[ctx.currentListSlot].push_back(target);
    auto* buffer = target->buffer.Get();
    auto transition = [&](ID3D12Resource* resource, D3D12_RESOURCE_STATES state) {
        return transitionResourceRange(&ctx, resource, 0, 1, D3D12_RESOURCE_STATE_COMMON, state);
    };
    if (auto r = transition(buffer, D3D12_RESOURCE_STATE_COPY_DEST); !r) return std::unexpected(r.error());
    ctx.commandList->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
    if (auto r = transition(depth->resource.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE); !r)
        return
            std::unexpected(r.error());
    D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
    src.pResource = depth->resource.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.pResource = buffer;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = footprint;
    frame_calls::record(FrameCall::CopyTextureToDeviceBuffer);
    ctx.commandList->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    if (auto r = transition(depth->resource.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE); !r)
        return
            std::unexpected(r.error());
    std::array<D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 2> rtvs{};
    auto end = std::ranges::copy(ctx.activePassRtvs, rtvs.begin()).out;
    if (ctx.additionalColorTarget) *end++ = ctx.additionalColorRtv;
    if (ctx.rasterMotionSelected) *end++ = ctx.activeMotionRtv;
    const UINT bound = ctx.activePassBoundColorCount == 0 ? 0 : static_cast<UINT>(end - rtvs.begin());
    ctx.commandList->OMSetRenderTargets(bound, bound ? rtvs.data() : nullptr, FALSE, &ctx.activePassDsv);
    if (auto r = transition(buffer, D3D12_RESOURCE_STATE_UNORDERED_ACCESS); !r)
        return
            std::unexpected(r.error());
    ctx.commandList->SetComputeRootSignature(program.depthRoot.Get());
    frame_calls::setPipelineState(ctx.commandList, program.reduceDepth.Get());
    ctx.cachedPso = nullptr;
    frame_calls::record(FrameCall::ResourceBinds);
    ctx.commandList->SetComputeRootUnorderedAccessView(1, target->address);
    const bool grouped = usesLayerRecords(program.entryRecords);
    const uint32_t maxLevels = grouped ? depthLevelsPerDispatch : 1;
    UINT w = width, h = height, srcPitch = pitch, offset = 512;
    do {
        const UINT next = offset + srcPitch * h;
        UINT constants[depthRootConstants]{w, h, srcPitch, offset, next, width, height, pitch};
        const UINT dispatchWidth = (w + 2 * depthReductionTile - 1) / (2 * depthReductionTile);
        const UINT dispatchHeight = (h + 2 * depthReductionTile - 1) / (2 * depthReductionTile);
        UINT levels = 0;
        do {
            offset += srcPitch * h;
            w = (w + 1) / 2;
            h = (h + 1) / 2;
            srcPitch = w * 4;
            ++levels;
        } while (levels < maxLevels && (w > 1 || h > 1));
        constants[legacyDepthRootConstants] = levels;
        frame_calls::record(FrameCall::ResourceBinds);
        ctx.commandList->SetComputeRoot32BitConstants(
            0, grouped ? depthRootConstants : legacyDepthRootConstants, constants, 0);
        frame_calls::dispatch(ctx.commandList, dispatchWidth, dispatchHeight, 1);
        if (w > 1 || h > 1) terrainUavBarrier(ctx, buffer);
    } while (w > 1 || h > 1);
    if (auto r = transition(buffer, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); !r)
        return
            std::unexpected(r.error());
    target->depth = depth->resource.Get();
    if (epoch) lastOcclusion = {ctx.recordingIdentity, owner, target, epoch};
    return target;
}

mcdr::Result<void> reserveTerrainOutputBudget(TerrainProgram& program, uint64_t minimum) {
    if (minimum > program.budget)
        return mcdr::err("terrain.allocate",
                         "Terrain output exceeds the configured budget");
    if (program.allocated > program.budget - minimum) {
        std::erase_if(program.batches, [&](const auto& batch) {
            if (program.allocated <= program.budget - minimum || batch.use_count() != 1) return false;
            program.allocated -= batch->visibleBytes + batch->argumentBytes;
            return true;
        });
        if (program.allocated > program.budget - minimum) {
            return mcdr::err("terrain.allocate", "In-flight terrain outputs exceed the configured budget");
        }
    }
    return {};
}

mcdr::Result<std::shared_ptr<TerrainBatch>> acquireTerrainBatch(TerrainProgram& program,
                                                                uint64_t visibleBytes,
                                                                uint64_t argumentBytes) {
    std::shared_ptr<TerrainBatch>* best = nullptr;
    for (auto& batch : program.batches) {
        if (batch.use_count() == 1 && batch->visibleBytes >= visibleBytes &&
            batch->argumentBytes >= argumentBytes && (!best || batch->visibleBytes < (*best)->visibleBytes)) {
            best = &batch;
        }
    }
    if (best) return *best;
    if (auto room = reserveTerrainOutputBudget(program, visibleBytes + argumentBytes); !room)
        return std::unexpected(room.error());
    const auto rounded = terrainAllocationBytes(visibleBytes);
    if (rounded <= program.budget - program.allocated - argumentBytes) visibleBytes = rounded;
    const uint64_t required = visibleBytes + argumentBytes;
    auto visible = terrainBuffer(program.device.Get(), visibleBytes);
    if (!visible) return std::unexpected<mcdr::Error>(visible.error());
    ComPtr<ID3D12Resource> arguments;
    if (argumentBytes != 0) {
        auto resource = terrainBuffer(program.device.Get(), argumentBytes);
        if (!resource) return std::unexpected(resource.error());
        arguments = std::move(*resource);
    }
    TerrainDescriptor visibleUav;
    TerrainDescriptor visibleSrv;
    if (program.entryRecords == TerrainEntryRecords::DirectHeap ||
        program.entryRecords == TerrainEntryRecords::DirectHeapLayer) {
        auto descriptor = acquireTerrainRawDescriptor(visible->Get(), 0, visibleBytes,
                                                      TerrainRawAccess::ReadWrite);
        if (!descriptor) return std::unexpected(descriptor.error());
        visibleUav = std::move(*descriptor);
    }
    if (program.entryRecords == TerrainEntryRecords::DirectHeapLayer) {
        auto descriptor = acquireTerrainRawDescriptor(visible->Get(), 0, visibleBytes, TerrainRawAccess::Read);
        if (!descriptor) return std::unexpected(descriptor.error());
        visibleSrv = std::move(*descriptor);
    }
    auto batch = std::make_shared<TerrainBatch>();
    batch->visible = *visible;
    batch->arguments = std::move(arguments);
    batch->visibleAddress = batch->visible->GetGPUVirtualAddress();
    if (batch->arguments) batch->argumentAddress = batch->arguments->GetGPUVirtualAddress();
    batch->visibleBytes = visibleBytes;
    batch->argumentBytes = argumentBytes;
    batch->visibleUav = std::move(visibleUav);
    batch->visibleSrv = std::move(visibleSrv);
    program.allocated += required;
    program.batches.push_back(batch);
    return batch;
}

mcdr::Result<void> packLayerVisibility(TerrainProgram& program, TerrainRecordingLease& lease,
                                       std::vector<TerrainLayerPageMetadata>& pages) {
    // Each shader uses offsets.w for the header, section records and compact meshlet stream.
    // Split only between pages so even a large caller budget never wraps a shader byte address.
    size_t first = 0;
    while (first < pages.size()) {
        uint64_t bytes = 0;
        auto end = first;
        while (end < pages.size()) {
            auto& page = pages[end].page;
            if (page.lengths[3] > INT_MAX - bytes) break;
            page.offsets[3] = static_cast<uint32_t>(bytes);
            bytes += page.lengths[3];
            ++end;
        }
        if (end == first) return mcdr::err("terrain.prepare", "Invalid visibility block size");
        auto acquired = acquireTerrainBatch(program, bytes, 0);
        if (!acquired) return std::unexpected(acquired.error());
        const auto& block = *lease.batches.emplace_back(std::move(*acquired));
        for (auto page = first; page < end; ++page) {
            pages[page].page.indices[3] = block.visibleUav.index;
            pages[page].visibleSrv = block.visibleSrv.index;
        }
        first = end;
    }
    std::memcpy(lease.metadata.pages, pages.data(), pages.size() * sizeof(TerrainLayerPageMetadata));
    return {};
}

struct TerrainPageTables {
    uint64_t reads;
    uint64_t writes;
};

mcdr::Result<void> TerrainMetadataUpload::ensureCapacity(ID3D12Device* device, uint64_t bytes) {
    if (bytes <= capacityBytes) return {};
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = deviceContext().caps.writeOnlyUploadHeap();
    D3D12_RESOURCE_DESC description{};
    description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    description.Width = terrainAllocationBytes(bytes);
    description.Height = 1;
    description.DepthOrArraySize = 1;
    description.MipLevels = 1;
    description.SampleDesc.Count = 1;
    description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> replacement;
    const HRESULT result = frame_calls::createCommittedResource(
        device, &heap, D3D12_HEAP_FLAG_NONE, &description,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&replacement));
    if (FAILED(result)) return mcdr::err("terrain.allocate", "Terrain metadata allocation failed");
    constexpr D3D12_RANGE readRange{};
    void* mapped = nullptr;
    if (FAILED(replacement->Map(0, &readRange, &mapped))) {
        return mcdr::err("terrain.allocate", "Terrain metadata mapping failed");
    }
    if (pages) buffer->Unmap(0, nullptr);
    buffer = std::move(replacement);
    pages = mapped;
    address = buffer->GetGPUVirtualAddress();
    capacityBytes = description.Width;
    return {};
}

mcdr::Result<TerrainPageTables> bindTerrainPageTables(CommandContext& context, ID3D12Device& device,
                                                      const TerrainBatchInputs& inputs,
                                                      uint32_t firstRead,
                                                      const TerrainRecordingLease& lease) {
    const UINT count = inputs.batchCount;
    const uint32_t readCount = inputs.bindingCount - firstRead;
    auto table = allocateDrawDescriptors(&context, count * (readCount + 1u));
    if (!table) return std::unexpected<mcdr::Error>(table.error());
    restoreDrawHeap(&context);
    const SIZE_T increment = device.GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto read = table->cpu;
    const SIZE_T writeOffset = increment * count * readCount;
    D3D12_CPU_DESCRIPTOR_HANDLE write{read.ptr + writeOffset};
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R32_TYPELESS;
    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_R32_TYPELESS;
    uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    for (uint32_t page = 0; page < count; ++page) {
        const uint32_t pageStart = page * inputs.bindingCount;
        for (uint32_t index = pageStart + firstRead; index < pageStart + inputs.bindingCount; ++index) {
            auto* object = static_cast<Dx12Object*>(inputs.buffers[index]);
            srv.Buffer.FirstElement = inputs.offsets[index] / 4u;
            srv.Buffer.NumElements = static_cast<UINT>(inputs.lengths[index] / 4u);
            frame_calls::createShaderResourceView(&device, object->resource.Get(), &srv, read);
            read.ptr += increment;
        }
        const auto& batch = lease.batches[page];
        uav.Buffer.NumElements = static_cast<UINT>(batch->visibleBytes / 4u);
        frame_calls::createUnorderedAccessView(&device, batch->visible.Get(), nullptr, &uav, write);
        write.ptr += increment;
    }
    return TerrainPageTables{table->gpu.ptr, table->gpu.ptr + writeOffset};
}

void appendTerrainBufferRead(std::vector<vanilla::PassResourceUse>& declarations,
                              Dx12Object* object, uint64_t version, D3D12_RESOURCE_STATES state) {
    const auto required = isUploadHeap(object->heapType)
                              ? D3D12_RESOURCE_STATE_GENERIC_READ : state;
    declarations.push_back({object, version, 0, 1, vanilla::ResourceAccess::Read,
                            static_cast<uint32_t>(required)});
}

void appendTerrainGraphicsInputs(std::vector<vanilla::PassResourceUse>& declarations,
                                 const CommandContext& context, uint64_t version) {
    for (const auto& range : context.graphicsInputRanges) {
        declarations.push_back({range.owner ? nullptr : range.object, version,
                                range.firstSubresource, range.subresourceCount,
                                static_cast<vanilla::ResourceAccess>(range.access), range.state,
                                UINT32_MAX, vanilla::ExternalResourceState::Tracked,
                                range.owner ? range.object->resource.Get() : nullptr,
                                static_cast<uint32_t>(isUploadHeap(range.object->heapType)
                                    ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COMMON)});
    }
}

}

mcdr::Result<void*> createTerrainWorkGraph(const TerrainProgramDescription& description) {
    if (!description.nodes || description.nodesBytes == 0 || !description.initialize ||
        description.initializeBytes == 0 || !description.finalize || description.finalizeBytes == 0 ||
        description.uniformCount > maxTerrainUniforms - (description.reduceDepth ? 1u : 0u) ||
        (description.uniformCount != 0 && !description.uniformRegisters) ||
        description.budget == 0) {
        return mcdr::err("terrain.create", "Invalid terrain program description");
    }
    auto program = std::make_shared<TerrainProgram>();
    program->device = deviceContext().device;
    if (!program->device) return mcdr::err("terrain.create", "No active D3D12 device");
    program->uniformCount = description.uniformCount;
    program->budget = description.budget;
    const bool compact = description.entryRecords == TerrainEntryRecords::CompactLayer;
    program->entryRecords = compact ? TerrainEntryRecords::DirectHeapLayer : description.entryRecords;
    program->instanceStride = compact ? 16u : 32u;
    program->candidateLayout = description.candidateLayout;
    const bool table = description.entryRecords == TerrainEntryRecords::PageTable;
    const bool indirectLayer = program->entryRecords == TerrainEntryRecords::DirectHeapLayer;
    const bool directHeap = description.entryRecords == TerrainEntryRecords::DirectHeap || indirectLayer;
    const bool layer = usesLayerRecords(program->entryRecords);
    if (layer && deviceContext().caps.resourceBindingTier < D3D12_RESOURCE_BINDING_TIER_3) {
        return mcdr::err("terrain.create", "Terrain layer bindings require Resource Binding Tier 3");
    }
    if (description.entryRecords == TerrainEntryRecords::PageGroup) {
        const uint32_t commonBindings = description.uniformCount + 1u + (description.reduceDepth ? 1u : 0u);
        program->batchCapacity = std::min(maxTerrainWorkGraphBatches,
                                          (maxGraphRootBindings - commonBindings) / pageGraphBindingCount);
        program->recordBytes = sizeof(TerrainPageEntryRecord);
    } else if (layer) {
        program->batchCapacity = maxTerrainWorkGraphLayerPages;
        program->recordBytes = sizeof(TerrainPageEntryRecord);
    }
    std::vector<mcdr::workgraph::RootBinding> bindings;
    bindings.reserve(
        description.uniformCount + 2u + (layer ? 2u : program->batchCapacity * pageGraphBindingCount));
    for (uint32_t index = 0; index < description.uniformCount; ++index) {
        const uint32_t shaderRegister = description.uniformRegisters[index];
        if (shaderRegister == 8 || shaderRegister == 9 || shaderRegister > 63 ||
            std::any_of(bindings.begin(), bindings.end(), [shaderRegister](const auto& binding) {
                return binding.shaderRegister == shaderRegister;
            }))
            return mcdr::err("terrain.create", "Invalid or duplicate terrain uniform register");
        bindings.push_back({0, shaderRegister, 0});
    }
    bindings.push_back({0, 8, 0});
    if (directHeap) {
        bindings.push_back({1, terrainPageMetadataRegister, 0});
    } else if (table) {
        bindings.push_back({3, 15, terrainPageTableSpace, UINT_MAX});
        bindings.push_back({4, 0, terrainPageTableSpace, UINT_MAX});
    } else {
        for (uint32_t page = 0; page < program->batchCapacity; ++page) {
            bindings.push_back({1, 15, page});
            bindings.push_back({1, 16, page});
            bindings.push_back({2, 0, page});
        }
    }
    if (description.reduceDepth) bindings.push_back({1, 17, 0});
    const mcdr::workgraph::ProgramDescription graphDescription{
        .dxil = description.nodes,
        .dxilSize = description.nodesBytes,
        .programName = L"Terrain",
        .entryName = L"SectionEntry",
        .entryArrayIndex = 0,
        .recordSize = program->recordBytes,
        .bindings = bindings.data(),
        .bindingCount = static_cast<uint32_t>(bindings.size()),
        .backingBudget = description.budget,
        .resourceHeapDirectlyIndexed = directHeap,
    };
    auto graph = mcdr::workgraph::createProgram(graphDescription);
    if (!graph) return std::unexpected<mcdr::Error>(graph.error());
    program->graph = *graph;
    D3D12_ROOT_PARAMETER parameters[3]{};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameters[0].Descriptor.ShaderRegister = 8;
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    parameters[1].Descriptor.ShaderRegister = 0;
    parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    parameters[2].Descriptor.ShaderRegister = 1;
    D3D12_ROOT_SIGNATURE_DESC rootDescription{};
    if (indirectLayer) {
        parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        parameters[0].Descriptor.ShaderRegister = terrainPageMetadataRegister;
        parameters[1].Descriptor.ShaderRegister = 1;
        parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        parameters[2].Constants = {9, 0, 2};
        rootDescription.Flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
    }
    rootDescription.NumParameters = 3;
    rootDescription.pParameters = parameters;
    ComPtr<ID3DBlob> serialized;
    ComPtr<ID3DBlob> errors;
    HRESULT result = D3D12SerializeRootSignature(&rootDescription, D3D_ROOT_SIGNATURE_VERSION_1,
                                                 &serialized, &errors);
    if (FAILED(result)) return mcdr::err("terrain.create", "Argument root signature serialization failed");
    result = program->device->CreateRootSignature(0, serialized->GetBufferPointer(),
                                                  serialized->GetBufferSize(), IID_PPV_ARGS(&program->root));
    if (FAILED(result)) return mcdr::err("terrain.create", "Argument root signature creation failed");
    D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};
    pipeline.pRootSignature = program->root.Get();
    pipeline.CS = {description.initialize, description.initializeBytes};
    result = program->device->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(&program->initialize));
    if (FAILED(result)) return mcdr::err("terrain.create", "Terrain initialization PSO creation failed");
    pipeline.CS = {description.finalize, description.finalizeBytes};
    result = program->device->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(&program->finalize));
    if (FAILED(result)) return mcdr::err("terrain.create", "Terrain argument PSO creation failed");
    if (description.reduceDepth) {
        D3D12_ROOT_PARAMETER depthParams[2]{};
        depthParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        depthParams[0].Constants.Num32BitValues = layer
                                                      ? depthRootConstants
                                                      : legacyDepthRootConstants;
        depthParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        rootDescription.NumParameters = 2;
        rootDescription.pParameters = depthParams;
        rootDescription.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
        serialized.Reset();
        errors.Reset();
        if (FAILED(
            D3D12SerializeRootSignature(&rootDescription, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, &errors
            )) ||
            FAILED(
                program->device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->
                    GetBufferSize(), IID_PPV_ARGS(&program->depthRoot))))
            return mcdr::err("terrain.create", "Depth pyramid root signature creation failed");
        pipeline.pRootSignature = program->depthRoot.Get();
        pipeline.CS = {description.reduceDepth, description.reduceDepthBytes};
        if (FAILED(
            program->device->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(&program->reduceDepth))))
            return mcdr::err("terrain.create", "Depth pyramid PSO creation failed");
        if (indirectLayer) {
            const auto* bytes = static_cast<const std::byte*>(description.reduceDepth);
            program->reductionCode.assign(bytes, bytes + description.reduceDepthBytes);
        }
    }
    return new TerrainProgramHandle{std::move(program)};
}

void destroyTerrainWorkGraph(void* program) {
    delete static_cast<TerrainProgramHandle*>(program);
}

mcdr::Result<void> prepareTerrainWorkGraph(void* opaqueContext, void* opaqueProgram,
                                           const TerrainBatchInputs& inputs, void** outBatches) {
    auto* context = static_cast<CommandContext*>(opaqueContext);
    auto* handle = static_cast<TerrainProgramHandle*>(opaqueProgram);
    if (!context || !context->listOpen || !context->commandList || !handle ||
        inputs.batchCount > handle->program->batchCapacity ||
        handle->program->device.Get() != deviceContext().device.Get()) {
        return mcdr::err("terrain.prepare", "Invalid terrain context or batch bindings");
    }
    auto& program = *handle->program;
    const bool table = program.entryRecords == TerrainEntryRecords::PageTable;
    const bool indirectLayer = program.entryRecords == TerrainEntryRecords::DirectHeapLayer;
    const bool directHeap = program.entryRecords == TerrainEntryRecords::DirectHeap || indirectLayer;
    const bool layer = usesLayerRecords(program.entryRecords);
    const bool regions = program.candidateLayout == TerrainCandidateLayout::Regions;
    const bool residentRegions = program.candidateLayout == TerrainCandidateLayout::ResidentRegions;
    if (layer != (inputs.submission == TerrainPageSubmission::Layer ||
                  inputs.submission == TerrainPageSubmission::IndirectLayer) ||
        indirectLayer != (inputs.submission == TerrainPageSubmission::IndirectLayer))
        return mcdr::err("terrain.prepare", "Terrain submission does not match program record layout");
    if (layer && inputs.batchCount == 0) return {};
    if (inputs.bindingCount != program.uniformCount + (residentRegions ? 4u : 3u))
        return mcdr::err("terrain.prepare", "Invalid terrain binding count");
    if (inputs.batchCount == 0 || !inputs.buffers || !inputs.offsets || !inputs.lengths ||
        !inputs.sectionCounts || !inputs.meshletCapacities || !outBatches)
        return mcdr::err("terrain.prepare", "Invalid terrain batch bindings");
    if (indirectLayer && (!inputs.vertexBuffers || !inputs.vertexOffsets || !inputs.vertexLengths))
        return mcdr::err("terrain.prepare", "Missing terrain vertex ranges");
    const uint64_t resourceVersion = vanilla::frozenResourceVersion(opaqueContext);
    if (resourceVersion == 0) return mcdr::err("terrain.prepare", "No frozen vanilla resource version");
    const uint32_t globalsIndex = program.uniformCount;
    const uint32_t candidatesIndex = globalsIndex + 1;
    const uint32_t atlasIndex = globalsIndex + 2;
    const uint32_t membershipIndex = atlasIndex + 1;
    if (inputs.sharedPrefix && (!indirectLayer || !residentRegions || inputs.sharedPrefix != candidatesIndex))
        return mcdr::err("terrain.prepare", "Invalid shared terrain binding prefix");
    const uint32_t pageStride = inputs.bindingCount - inputs.sharedPrefix;
    const auto globalsMinBytes = program.globalsMinBytes();
    auto& [declarations, records, initializationBarriers, layerPages] = terrainPrepareScratch;
    layerPages.clear();
    if (indirectLayer) layerPages.reserve(inputs.batchCount);
    declarations.clear();
    declarations.reserve(
        program.uniformCount + (inputs.bindingCount - globalsIndex + 2u) * inputs.batchCount + 2u);
    std::array<uint64_t, maxGraphRootBindings> graphAddresses{};
    records.clear();
    records.reserve(inputs.batchCount);
    initializationBarriers.clear();
    // Drop the cache before selecting idle outputs. Each reader still owns its command slot's lease.
    program.visibility = {};
    TerrainLayerDraw draw;
    std::shared_ptr<TerrainRecordingLease> lease;
    for (const auto& available : program.recordingPool) {
        if (available.use_count() != 1) continue;
        available->batches.clear();
        available->vertices.clear();
        available->depth.reset();
        available->depthScope = 0;
        available->recordingIdentity.reset();
        if (!lease) lease = available;
    }
    if (!lease) {
        lease = std::make_shared<TerrainRecordingLease>();
        program.recordingPool.push_back(lease);
    }
    if (indirectLayer) lease->vertices.reserve(inputs.batchCount);
    else lease->batches.reserve(inputs.batchCount);
    if (directHeap) {
        const auto stride = indirectLayer ? sizeof(TerrainLayerPageMetadata) : sizeof(TerrainPageMetadata);
        if (auto metadata = lease->metadata.ensureCapacity(program.device.Get(), inputs.batchCount * stride);
            !metadata) return std::unexpected(metadata.error());
    }

    std::array<Dx12Object*, maxTerrainUniforms + 4> previousReads{};
    Dx12Object* previousVertex = nullptr;
    uint32_t layerSlots = 0;
    for (uint32_t page = 0; page < inputs.batchCount; ++page) {
        // Later V3 pages only address the suffix starting at candidatesIndex.
        const auto first = page * pageStride;
        const auto* buffers = inputs.buffers + first;
        const auto* offsets = inputs.offsets + first;
        const auto* lengths = inputs.lengths + first;
        const uint32_t sectionCount = inputs.sectionCounts[page];
        const uint32_t meshletCapacity = inputs.meshletCapacities[page];
        if (sectionCount == 0 || sectionCount > 65535u * terrainEntriesPerGroup ||
            meshletCapacity == 0 || meshletCapacity > UINT32_MAX - meshletsPerIndirectSlot + 1u) {
            return mcdr::err("terrain.prepare", "Invalid terrain candidate count");
        }
        const uint64_t visibleBytes = 32ull + uint64_t{sectionCount} * program.instanceStride + meshletCapacity * 8ull;
        if (visibleBytes > INT_MAX) return mcdr::err("terrain.prepare", "Terrain visible table exceeds 2 GB");
        const uint32_t sectionGroups = (sectionCount + terrainEntriesPerGroup - 1u) / terrainEntriesPerGroup;
        const uint64_t candidateBytes = sectionCount * terrainSectionBytes + (regions
                                            ? sectionGroups * terrainRegionBytes
                                            : 0u);
        const auto globalsBytes = inputs.sharedPrefix ? inputs.lengths[globalsIndex] : lengths[globalsIndex];
        if (globalsBytes < globalsMinBytes || lengths[candidatesIndex] < candidateBytes ||
            (regions && lengths[candidatesIndex] != candidateBytes) ||
            lengths[atlasIndex] < 16 || lengths[atlasIndex] % 16 != 0) {
            return mcdr::err("terrain.prepare", "Terrain input schema does not match buffer lengths");
        }
        uint32_t regionCount = regions ? sectionGroups : 0u;
        if (residentRegions) {
            const auto regionBytes = lengths[candidatesIndex] - candidateBytes;
            const auto count = regionBytes / terrainRegionBytes;
            if (regionBytes % terrainRegionBytes != 0 || count < sectionGroups || count > sectionCount) {
                return mcdr::err("terrain.prepare", "Invalid resident terrain region length");
            }
            const auto membershipBytes = lengths[membershipIndex];
            if (membershipBytes != count * terrainMembershipBytes) {
                return mcdr::err("terrain.prepare", "Invalid resident terrain membership length");
            }
            regionCount = static_cast<uint32_t>(count);
        }
        if (!inputs.sharedPrefix && page != 0 &&
            (!std::equal(buffers, buffers + globalsIndex, inputs.buffers) ||
             !std::equal(offsets, offsets + globalsIndex, inputs.offsets) ||
             !std::equal(lengths, lengths + globalsIndex, inputs.lengths))) {
            return mcdr::err("terrain.prepare", "Terrain pages must share uniform slices");
        }

        const uint32_t pageGraphBinding = globalsIndex + 1u + page * pageGraphBindingCount;
        D3D12_GPU_VIRTUAL_ADDRESS globalsAddress = 0;
        D3D12_GPU_VIRTUAL_ADDRESS atlasAddress = 0;
        TerrainLayerPageMetadata layerMetadata{};
        auto& metadata = layerMetadata.page;
        const auto firstBinding = inputs.sharedPrefix ? candidatesIndex : globalsIndex;
        for (uint32_t index = page == 0 ? 0u : firstBinding; index < inputs.bindingCount; ++index) {
            auto* buffer = static_cast<Dx12Object*>(buffers[index]);
            const bool constant = index <= globalsIndex;
            if (!buffer || buffer->kind != Dx12Object::Kind::Buffer || !buffer->resource || buffer->size < 0
                ||
                buffer->heapType == D3D12_HEAP_TYPE_READBACK || offsets[index] > static_cast<uint64_t>(buffer
                    ->size) ||
                lengths[index] > static_cast<uint64_t>(buffer->size) - offsets[index] || lengths[index] ==
                0) {
                return mcdr::err("terrain.prepare", "Invalid terrain raw buffer or uniform range");
            }
            const bool changed = std::exchange(previousReads[index], buffer) != buffer;
            const auto address = buffer->bufferAddress + offsets[index];
            if (address % (constant ? 256u : 4u) != 0) {
                return mcdr::err("terrain.prepare", "Misaligned terrain raw buffer or uniform range");
            }
            if (index == globalsIndex) globalsAddress = address;
            if (index == atlasIndex) atlasAddress = address;
            if (constant && page == 0) graphAddresses[index] = address;
            if (!constant) {
                if (table && (lengths[index] % 4u != 0 || lengths[index] / 4u > UINT_MAX)) {
                    return mcdr::err("terrain.prepare", "Invalid terrain page view length");
                }
                if (directHeap) {
                    if (!buffer->terrainRawSrv.lease || lengths[index] % 4u != 0 ||
                        offsets[index] > UINT32_MAX || lengths[index] > UINT32_MAX - offsets[index]) {
                        return mcdr::err("terrain.prepare",
                                         "Invalid terrain direct descriptor or byte range");
                    }
                    const auto slice = index - candidatesIndex;
                    metadata.indices[slice] = buffer->terrainRawSrv.index;
                    metadata.offsets[slice] = static_cast<uint32_t>(offsets[index]);
                    metadata.lengths[slice] = static_cast<uint32_t>(lengths[index]);
                }
                if (!layer) graphAddresses[pageGraphBinding + index - candidatesIndex] = address;
            }
            if (changed) {
                appendTerrainBufferRead(declarations, buffer, resourceVersion,
                                        constant ? D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER
                                                 : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
        }

        const uint32_t perCommand = indirectLayer ? meshletsPerLayerCommand : meshletsPerIndirectSlot;
        const uint32_t slots = (meshletCapacity + perCommand - 1u) / perCommand;
        const uint32_t gridX = regionCount != 0
                                   ? (regionCount + terrainEntriesPerGroup - 1u) / terrainEntriesPerGroup
                                   : sectionGroups;
        records.push_back({gridX, 1, 1, sectionCount, meshletCapacity, page, 0u, regionCount});
        if (directHeap) {
            metadata.lengths[3] = static_cast<uint32_t>(visibleBytes);
            metadata.sectionCount = sectionCount;
            metadata.meshletCapacity = meshletCapacity;
        }
        if (indirectLayer) {
            const auto range = terrainVertexRange(inputs.vertexBuffers[page], inputs.vertexOffsets[page],
                                                  inputs.vertexLengths[page]);
            if (!range) return std::unexpected(range.error());
            const auto& vertices = lease->vertices.emplace_back(*range);
            auto* vertex = vertices.object;
            layerMetadata.vertexSrv = vertices.index;
            layerMetadata.vertexOffset = vertices.offset;
            layerMetadata.vertexBytes = vertices.bytes;
            if (previousVertex != vertex) {
                appendTerrainBufferRead(declarations, vertex, resourceVersion,
                                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                previousVertex = vertex;
            }
            layerSlots += slots;
            layerPages.push_back(layerMetadata);
            continue;
        }
        auto acquired = acquireTerrainBatch(program, visibleBytes, slots * 16ull);
        if (!acquired) return std::unexpected(acquired.error());
        auto& batch = *lease->batches.emplace_back(std::move(*acquired));
        batch.atlasObject = static_cast<Dx12Object*>(buffers[atlasIndex]);
        batch.globalsObject = static_cast<Dx12Object*>(buffers[globalsIndex]);
        batch.atlasAddress = atlasAddress;
        batch.globalsAddress = globalsAddress;
        batch.slots = slots;
        batch.fence = context->fence.Get();
        batch.serial = context->fenceValue + 1;
        batch.resourceVersion = resourceVersion;
        batch.recordingIdentity = context->recordingIdentity;
        if (directHeap) {
            metadata.indices[3] = batch.visibleUav.index;
            static_cast<TerrainPageMetadata*>(lease->metadata.pages)[page] = metadata;
        }
        if (!layer) graphAddresses[pageGraphBinding + 2u] = batch.visibleAddress;
    }

    if (indirectLayer) {
        lease->recordingIdentity = context->recordingIdentity;
        draw = {lease, context->recordingIdentity, context->fence.Get(), context->fenceValue + 1,
                resourceVersion, static_cast<Dx12Object*>(inputs.buffers[globalsIndex]), graphAddresses[globalsIndex]};
        lease->commandCount = layerSlots;
        const uint64_t required = terrainLayerCountBytes + static_cast<uint64_t>(layerSlots) * terrainLayerCommandBytes;
        if (required > lease->reservedCommandBytes) {
            const uint64_t added = required - lease->reservedCommandBytes;
            if (auto room = reserveTerrainOutputBudget(program, added); !room) return std::unexpected(room.error());
            // Charge live command slots only. Padding in the last placement block stays inaccessible.
            if (required > terrainAllocationBytes(lease->reservedCommandBytes)) {
                auto arguments = terrainBuffer(program.device.Get(), terrainAllocationBytes(required));
                if (!arguments) return std::unexpected(arguments.error());
                lease->arguments = std::move(*arguments);
                lease->argumentAddress = lease->arguments->GetGPUVirtualAddress();
            }
            lease->reservedCommandBytes = required;
            program.allocated += added;
        }
        if (auto packed = packLayerVisibility(program, *lease, layerPages); !packed)
            return std::unexpected(packed.error());
    }
    initializationBarriers.resize(lease->batches.size() + (indirectLayer ? 1u : 0u));
    for (size_t index = 0; index < lease->batches.size(); ++index) {
        const auto& batch = *lease->batches[index];
        initializationBarriers[index].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        initializationBarriers[index].UAV.pResource = batch.visible.Get();
        declarations.push_back({nullptr, resourceVersion, 0, 1, vanilla::ResourceAccess::Uav,
                                static_cast<uint32_t>(D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                                static_cast<uint32_t>(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                                vanilla::ExternalResourceState::Tracked, batch.visible.Get(),
                                D3D12_RESOURCE_STATE_COMMON});
        if (!indirectLayer) {
            declarations.push_back({nullptr, resourceVersion, 0, 1, vanilla::ResourceAccess::Uav,
                                    static_cast<uint32_t>(D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                                    static_cast<uint32_t>(D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT),
                                    vanilla::ExternalResourceState::Tracked, batch.arguments.Get(),
                                    D3D12_RESOURCE_STATE_COMMON});
        }
    }

    if (indirectLayer) {
        declarations.push_back({nullptr, resourceVersion, 0, 1, vanilla::ResourceAccess::Uav,
                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,
                                vanilla::ExternalResourceState::Tracked, lease->arguments.Get(),
                                D3D12_RESOURCE_STATE_COMMON});
        auto& argumentBarrier = initializationBarriers.back();
        argumentBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        argumentBarrier.UAV.pResource = lease->arguments.Get();
    }

    const uint32_t firstPageBinding = globalsIndex + 1u;
    uint32_t addressCount = firstPageBinding;
    if (directHeap) {
        graphAddresses[addressCount++] = lease->metadata.address;
    } else if (table) {
        auto pageTables = bindTerrainPageTables(*context, *program.device.Get(), inputs, firstPageBinding,
                                                *lease);
        if (!pageTables) return std::unexpected(pageTables.error());
        graphAddresses[addressCount++] = pageTables->reads;
        graphAddresses[addressCount++] = pageTables->writes;
    } else {
        // Absent pages have no records, but their root descriptors still require valid addresses.
        for (uint32_t page = inputs.batchCount; page < program.batchCapacity; ++page) {
            const uint32_t pageBinding = firstPageBinding + page * pageGraphBindingCount;
            std::copy_n(graphAddresses.data() + firstPageBinding, pageGraphBindingCount,
                        graphAddresses.data() + pageBinding);
        }
        addressCount += program.batchCapacity * pageGraphBindingCount;
    }
    const auto failRecording = [&](const mcdr::Error& error) -> mcdr::Result<void> {
        vanilla::failRasterInputPass(opaqueContext);
        return std::unexpected<mcdr::Error>(error);
    };
    auto& recordingLeases = context->recordingLeases[context->currentListSlot];
    recordingLeases.push_back(handle->program);
    recordingLeases.push_back(lease);
    if (program.reduceDepth) {
        auto depth = recordDepthPyramid(*context, handle->program, inputs.layerScope);
        if (!depth) return failRecording(depth.error());
        if (*depth) {
            lease->depthScope = inputs.layerScope;
            lease->recordingIdentity = context->recordingIdentity;
            lease->depth = *depth;
            declarations.push_back({nullptr, resourceVersion, 0, 1, vanilla::ResourceAccess::Read,
                                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, UINT32_MAX,
                                    vanilla::ExternalResourceState::Tracked,
                                    (*depth)->buffer.Get(), D3D12_RESOURCE_STATE_COMMON});
        }
        graphAddresses[addressCount++] = *depth ? (*depth)->address : graphAddresses[globalsIndex] + 32u;
    }

    vanilla::DeclaredPassToken* token = nullptr;
    if (vanilla::beginDeclaredPass(opaqueContext, 1, declarations.data(),
                                   static_cast<uint32_t>(declarations.size()), 0, &token) != 1) {
        vanilla::failRasterInputPass(opaqueContext);
        return mcdr::err("terrain.prepare", vanilla::lastFailureText());
    }
    const auto bindArguments = [&](const TerrainBatch& batch) {
        frame_calls::setComputeRootConstantBufferView(context->commandList, 0, batch.globalsAddress);
        frame_calls::record(FrameCall::ResourceBinds, 2);
        context->commandList->SetComputeRootUnorderedAccessView(1, batch.visibleAddress);
        context->commandList->SetComputeRootUnorderedAccessView(2, batch.argumentAddress);
    };
    context->cachedPso = nullptr;
    const auto bindLayerArguments = [&] {
        const uint32_t constants[]{inputs.batchCount, layerSlots};
        frame_calls::record(FrameCall::ResourceBinds, 3);
        context->commandList->SetComputeRootShaderResourceView(0, lease->metadata.address);
        context->commandList->SetComputeRootUnorderedAccessView(1, lease->argumentAddress);
        context->commandList->SetComputeRoot32BitConstants(2, 2, constants, 0);
    };
    if (indirectLayer) {
        if (const auto bound = bindTerrainDescriptorHeap(context); !bound)
            return failRecording(bound.error());
    }
    context->commandList->SetComputeRootSignature(program.root.Get());
    frame_calls::setPipelineState(context->commandList, program.initialize.Get());
    if (indirectLayer) {
        bindLayerArguments();
        frame_calls::dispatch(context->commandList, (inputs.batchCount + 63u) / 64u, 1, 1);
    } else {
        for (uint32_t page = 0; page < inputs.batchCount; ++page) {
            bindArguments(*lease->batches[page]);
            frame_calls::dispatch(context->commandList, 1, 1, 1);
        }
    }
    frame_calls::resourceBarrier(context->commandList, static_cast<UINT>(initializationBarriers.size()),
                                 initializationBarriers.data());

    auto dispatched = mcdr::workgraph::dispatch(context, program.graph, records.data(), inputs.batchCount,
                                                program.recordBytes, graphAddresses.data(), addressCount);
    if (!dispatched) return failRecording(dispatched.error());

    context->commandList->SetComputeRootSignature(program.root.Get());
    frame_calls::setPipelineState(context->commandList, program.finalize.Get());
    if (indirectLayer) {
        bindLayerArguments();
        frame_calls::dispatch(context->commandList, (inputs.batchCount + 63u) / 64u, 1, 1);
    } else {
        for (uint32_t page = 0; page < inputs.batchCount; ++page) {
            const auto& batch = *lease->batches[page];
            bindArguments(batch);
            frame_calls::dispatch(context->commandList, (batch.slots + 63u) / 64u, 1, 1);
        }
    }
    TransitionBatch outputs(*context);
    for (const auto& batch : lease->batches) {
        if (const auto visible = outputs.transition({batch->visible.Get(), 0, 1, 1,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE}); !visible)
            return failRecording(visible.error());
        if (indirectLayer) continue;
        if (const auto arguments = outputs.transition({batch->arguments.Get(), 0, 1, 1,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT}); !arguments)
            return failRecording(arguments.error());
    }
    if (indirectLayer) {
        if (const auto arguments = outputs.transition({lease->arguments.Get(), 0, 1, 1,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT}); !arguments)
            return failRecording(arguments.error());
    }
    outputs.flush();
    if (vanilla::finishDeclaredPass(opaqueContext, token) != 1) {
        vanilla::failRasterInputPass(opaqueContext);
        return mcdr::err("terrain.prepare", vanilla::lastFailureText());
    }
    if (directHeap) {
        if (!terrainBatchOwner) terrainBatchOwner = TerrainBatchHandles::reserveRecordingThreadOwner();
        if (!terrainBatchOwner) {
            return failRecording(mcdr::Error{"terrain.prepare", "Terrain recording thread owners exhausted"});
        }
        if (const auto published = recordingThreadTerrainBatches.publish(
            handle->program, lease->batches, outBatches, terrainBatchOwner, draw); !published) {
            return failRecording(published.error());
        }
        if (indirectLayer && residentRegions && !program.reduceDepth && inputs.layerScope) {
            program.visibility = {lease, context->fence, context->recordingDiscarded, draw.serial, inputs.layerScope};
        }
    } else {
        const std::scoped_lock lock(legacyTerrainBatchMutex);
        if (const auto published = legacyTerrainBatches.publish(handle->program, lease->batches, outBatches);
            !published) {
            return failRecording(published.error());
        }
    }
    return {};
}

mcdr::Result<void> drawTerrainWorkGraph(void* opaqueContext, void* opaqueBatch,
                                        void* opaqueVertexBuffer, uint64_t vertexOffset,
                                        uint64_t vertexBytes) {
    auto* context = static_cast<CommandContext*>(opaqueContext);
    const auto handle = lookupTerrainBatch(opaqueBatch);
    auto* vertex = static_cast<Dx12Object*>(opaqueVertexBuffer);
    if (!context || !context->listOpen || !context->inRenderPass || !handle ||
        !context->currentPipeline || !context->currentPipeline->isMesh || handle->layer.outputs ||
        context->currentPipeline->terrainLayerSignature ||
        !context->currentPipeline->meshVisibleWork || !vertex || vertex->kind != Dx12Object::Kind::Buffer ||
        !vertex->resource || vertex->heapType == D3D12_HEAP_TYPE_READBACK || vertex->size < 4 ||
        vertexOffset > static_cast<uint64_t>(vertex->size) - 4 || vertexOffset % 4 != 0 ||
        vertexBytes > static_cast<uint64_t>(vertex->size) - vertexOffset || vertexBytes % 4 != 0 ||
        handle->batch->fence != context->fence.Get() || handle->batch->serial != context->fenceValue + 1 ||
        !context->recordingIdentity || handle->batch->recordingIdentity != context->recordingIdentity) {
        return mcdr::err("terrain.draw", "Invalid terrain draw context, visible MS pipeline or vertex range");
    }
    const auto failDraw = [&](std::unexpected<mcdr::Error> error) -> mcdr::Result<void> {
        vanilla::failRasterInputPass(opaqueContext);
        return error;
    };
    if (handle->batch->resourceVersion == 0 ||
        vanilla::frozenResourceVersion(opaqueContext) != handle->batch->resourceVersion) {
        return failDraw(mcdr::err("terrain.draw", "Terrain batch resource version is stale"));
    }
    auto& batch = *handle->batch;
    auto* pipeline = context->currentPipeline;
    ID3D12CommandSignature* signature = nullptr;
    const UINT baseParameter = pipeline->geometryParam + 3;
    for (const auto& cached : handle->program->signatures) {
        if (cached.root.Get() == pipeline->rootSignature.Get() && cached.baseParameter == baseParameter) {
            signature = cached.signature.Get();
            break;
        }
    }
    if (!signature) {
        D3D12_INDIRECT_ARGUMENT_DESC arguments[2]{};
        arguments[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
        arguments[0].Constant.RootParameterIndex = baseParameter;
        arguments[0].Constant.Num32BitValuesToSet = 1;
        arguments[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;
        D3D12_COMMAND_SIGNATURE_DESC description{};
        description.ByteStride = 16;
        description.NumArgumentDescs = 2;
        description.pArgumentDescs = arguments;
        ComPtr<ID3D12CommandSignature> created;
        const HRESULT result = handle->program->device->CreateCommandSignature(&description,
            pipeline->rootSignature.Get(), IID_PPV_ARGS(&created));
        if (FAILED(result))
            return failDraw(mcdr::err("terrain.draw",
                                      "Terrain indirect command signature creation failed"));
        signature = created.Get();
        handle->program->signatures.push_back({pipeline->rootSignature, std::move(created), baseParameter});
    }
    if (const auto collected = collectGraphicsInputs(opaqueContext, false, nullptr); !collected) {
        return failDraw(std::unexpected(collected.error()));
    }
    const auto vertexState = isUploadHeap(vertex->heapType)
                                 ? D3D12_RESOURCE_STATE_GENERIC_READ
                                 : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    const auto globalsState = isUploadHeap(batch.globalsObject->heapType)
                                  ? D3D12_RESOURCE_STATE_GENERIC_READ
                                  : D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
    const auto atlasState = isUploadHeap(batch.atlasObject->heapType)
                                ? D3D12_RESOURCE_STATE_GENERIC_READ
                                : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                  D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    auto& declarations = terrainDrawDeclarationsScratch;
    declarations.clear();
    declarations.reserve(5 + context->graphicsInputRanges.size());
    declarations.push_back({vertex, batch.resourceVersion, 0, 1,
                            vanilla::ResourceAccess::Read, static_cast<uint32_t>(vertexState)});
    declarations.push_back({batch.globalsObject, batch.resourceVersion, 0, 1,
                            vanilla::ResourceAccess::Read, static_cast<uint32_t>(globalsState)});
    declarations.push_back({batch.atlasObject, batch.resourceVersion, 0, 1,
                            vanilla::ResourceAccess::Read, static_cast<uint32_t>(atlasState)});
    declarations.push_back({nullptr, batch.resourceVersion, 0, 1, vanilla::ResourceAccess::Read,
                            static_cast<uint32_t>(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                                  D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
                            UINT32_MAX, vanilla::ExternalResourceState::Tracked, batch.visible.Get(),
                            D3D12_RESOURCE_STATE_COMMON});
    declarations.push_back({nullptr, batch.resourceVersion, 0, 1, vanilla::ResourceAccess::Read,
                            static_cast<uint32_t>(D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT),
                            UINT32_MAX, vanilla::ExternalResourceState::Tracked, batch.arguments.Get(),
                            D3D12_RESOURCE_STATE_COMMON});
    appendTerrainGraphicsInputs(declarations, *context, batch.resourceVersion);
    vanilla::DeclaredPassToken* token = nullptr;
    if (vanilla::beginDeclaredPass(opaqueContext, 2, declarations.data(),
                                   static_cast<uint32_t>(declarations.size()), 0, &token) != 1) {
        return failDraw(mcdr::err("terrain.draw", vanilla::lastFailureText()));
    }
    auto* graphicsPso = context->graphicsHasDepth ? pipeline->withDepth.Get() : pipeline->withoutDepth.Get();
    if (!graphicsPso) graphicsPso = pipeline->withDepth.Get();
    if (!graphicsPso) {
        return failDraw(mcdr::err("terrain.draw",
                                  "Terrain graphics pipeline state is unavailable after Work Graph preparation"));
    }
    if (context->cachedPso != graphicsPso) {
        frame_calls::setPipelineState(context->commandList, graphicsPso);
        context->cachedPso = graphicsPso;
    }
    const auto vertexAddress = vertex->bufferAddress + vertexOffset;
    const UINT segmentParam = pipeline->segmentParam;
    const UINT geometryParam = pipeline->geometryParam;
    if (context->submissionFailed.load() || context->recordingFailed.load()) {
        context->recordingFailed.store(true, std::memory_order_release);
        return failDraw(mcdr::err("terrain.draw", "Terrain recording failed before drawing"));
    }
    frame_calls::setGraphicsRootConstantBufferView(context->commandList, segmentParam, batch.globalsAddress);
    frame_calls::record(FrameCall::ResourceBinds, 3);
    context->commandList->SetGraphicsRootShaderResourceView(geometryParam, vertexAddress);
    context->commandList->SetGraphicsRootShaderResourceView(geometryParam + 1, batch.visibleAddress);
    context->commandList->SetGraphicsRootShaderResourceView(geometryParam + 2, batch.atlasAddress);
    frame_calls::executeIndirect(context->commandList, signature, batch.slots, batch.arguments.Get(), 0, nullptr, 0);
    recordDepthAttachmentDraw(context);
    if (pipeline->rasterMotionWritesWorldColor) {
        for (size_t index = 0; index < context->activeColorTargetsTouched.size(); ++index) {
            context->activeColorTargetsTouched[index] = true;
        }
        if (!context->activeColorTargets.empty()) context->colorTargetsWritten = true;
    }
    if (vanilla::finishDeclaredPass(opaqueContext, token) != 1) {
        return failDraw(mcdr::err("terrain.draw", vanilla::lastFailureText()));
    }
    return {};
}

mcdr::Result<void*> tryReuseTerrainLayer(void* opaqueContext, void* opaqueProgram,
                                          const TerrainLayerReuse& inputs) {
    auto* context = static_cast<CommandContext*>(opaqueContext);
    auto* handle = static_cast<TerrainProgramHandle*>(opaqueProgram);
    if (!context || !context->listOpen || !context->commandList || !context->recordingIdentity ||
        context->submissionFailed.load() || context->recordingFailed.load() || !handle ||
        handle->program->device.Get() != deviceContext().device.Get() || !inputs.producerScope ||
        !inputs.pageCount || inputs.pageCount > handle->program->batchCapacity ||
        !inputs.vertexBuffers || !inputs.vertexOffsets || !inputs.vertexLengths)
        return mcdr::err("terrain.reuse", "Invalid terrain reuse inputs");
    const auto& source = handle->program->visibility;
    // An aborted list can leave the same serial available to a later, unrelated submission.
    if (!source.outputs || source.scope != inputs.producerScope || source.fence.Get() != context->fence.Get() ||
        source.serial > context->fenceValue || !source.discarded || source.discarded->load(std::memory_order_acquire) ||
        source.outputs->vertices.size() != inputs.pageCount || !terrainBatchOwner) return nullptr;
    const auto version = vanilla::frozenResourceVersion(opaqueContext);
    auto* globals = static_cast<Dx12Object*>(inputs.globals);
    const auto globalsMinBytes = handle->program->globalsMinBytes();
    if (!version || !globals || globals->kind != Dx12Object::Kind::Buffer || !globals->resource ||
        globals->heapType == D3D12_HEAP_TYPE_READBACK || globals->size < 0 ||
        inputs.globalsBytes < globalsMinBytes ||
        inputs.globalsOffset % D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT ||
        inputs.globalsOffset > static_cast<uint64_t>(globals->size) ||
        inputs.globalsBytes > static_cast<uint64_t>(globals->size) - inputs.globalsOffset)
        return mcdr::err("terrain.reuse", "Invalid terrain globals range or resource version");
    const auto& batches = source.outputs->batches;
    for (uint32_t page = 0; page < inputs.pageCount; ++page) {
        const auto range = terrainVertexRange(inputs.vertexBuffers[page], inputs.vertexOffsets[page],
                                              inputs.vertexLengths[page]);
        if (!range) return std::unexpected(range.error());
        if (*range != source.outputs->vertices[page]) return nullptr;
    }
    const TerrainLayerDraw draw{source.outputs, context->recordingIdentity, context->fence.Get(),
                                context->fenceValue + 1, version, globals,
                                globals->bufferAddress + inputs.globalsOffset};
    void* result = nullptr;
    const auto published = recordingThreadTerrainBatches.publish(handle->program, batches, &result, terrainBatchOwner, draw);
    if (!published) return std::unexpected(published.error());
    auto& leases = context->recordingLeases[context->currentListSlot];
    leases.push_back(handle->program);
    leases.push_back(source.outputs);
    retainObjectForRecording(context, globals);
    for (const auto& vertex : source.outputs->vertices) retainObjectForRecording(context, vertex.object);
    return result;
}

mcdr::Result<void> drawTerrainWorkGraphLayer(void* opaqueContext, void* opaqueBatch) {
    auto* context = static_cast<CommandContext*>(opaqueContext);
    if (!context || !context->listOpen || !context->inRenderPass ||
        !context->currentPipeline || !context->currentPipeline->terrainLayerSignature ||
        !TerrainBatchHandles::belongsToRecordingThread(opaqueBatch)) {
        return mcdr::err("terrain.draw", "Invalid terrain layer draw context or pipeline");
    }
    const auto handle = lookupTerrainBatch(opaqueBatch);
    if (!handle || !handle->layer.outputs || !context->recordingIdentity)
        return mcdr::err("terrain.draw", "Terrain layer handle is stale");
    const auto& draw = handle->layer;
    const auto& layer = *draw.outputs;
    if (draw.fence != context->fence.Get() || draw.serial != context->fenceValue + 1 ||
        draw.recordingIdentity != context->recordingIdentity ||
        draw.resourceVersion != vanilla::frozenResourceVersion(opaqueContext)) {
        return mcdr::err("terrain.draw", "Terrain layer handle is stale");
    }
    const auto failDraw = [&](mcdr::Error error) -> mcdr::Result<void> {
        vanilla::failRasterInputPass(opaqueContext);
        return std::unexpected(std::move(error));
    };
    if (const auto collected = collectGraphicsInputs(opaqueContext, false, nullptr); !collected)
        return failDraw(collected.error());
    const auto version = draw.resourceVersion;
    auto& declarations = terrainDrawDeclarationsScratch;
    declarations.clear();
    declarations.reserve(layer.batches.size() + layer.vertices.size() + context->graphicsInputRanges.size() + 2);
    if (!layer.metadata.buffer || !layer.arguments)
        return failDraw(mcdr::Error{"terrain.draw", "Terrain layer outputs are missing"});
    appendTerrainBufferRead(declarations, draw.globalsObject, version,
                            D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
    Dx12Object* previousVertex = nullptr;
    for (const auto& vertex : layer.vertices) {
        if (previousVertex == vertex.object) continue;
        appendTerrainBufferRead(declarations, vertex.object, version, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        previousVertex = vertex.object;
    }
    for (const auto& batch : layer.batches) {
        declarations.push_back({nullptr, version, 0, 1, vanilla::ResourceAccess::Read,
                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                UINT32_MAX, vanilla::ExternalResourceState::Tracked, batch->visible.Get(),
                                D3D12_RESOURCE_STATE_COMMON});
    }
    declarations.push_back({nullptr, version, 0, 1, vanilla::ResourceAccess::Read,
                            D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,
                            UINT32_MAX, vanilla::ExternalResourceState::Tracked, layer.arguments.Get(),
                            D3D12_RESOURCE_STATE_COMMON});
    appendTerrainGraphicsInputs(declarations, *context, version);
    vanilla::DeclaredPassToken* token = nullptr;
    if (vanilla::beginDeclaredPass(opaqueContext, 2, declarations.data(),
                                   static_cast<uint32_t>(declarations.size()), 0, &token) != 1)
        return failDraw(mcdr::Error{"terrain.draw", vanilla::lastFailureText()});
    if (context->submissionFailed.load() || context->recordingFailed.load())
        return failDraw(mcdr::Error{"terrain.draw", "Terrain recording failed before drawing"});
    auto* pipeline = context->currentPipeline;
    auto* list = context->commandList;
    frame_calls::setGraphicsRootConstantBufferView(list, pipeline->segmentParam, draw.globalsAddress);
    frame_calls::record(FrameCall::ResourceBinds);
    list->SetGraphicsRootShaderResourceView(pipeline->geometryParam, layer.metadata.address);
    frame_calls::executeIndirect(list, pipeline->terrainLayerSignature.Get(), layer.commandCount, layer.arguments.Get(),
                          terrainLayerCountBytes, layer.arguments.Get(), 0);
    recordDepthAttachmentDraw(context);
    if (pipeline->rasterMotionWritesWorldColor) {
        std::fill(context->activeColorTargetsTouched.begin(), context->activeColorTargetsTouched.end(), true);
        if (!context->activeColorTargets.empty()) context->colorTargetsWritten = true;
    }
    if (vanilla::finishDeclaredPass(opaqueContext, token) != 1)
        return failDraw(mcdr::Error{"terrain.draw", vanilla::lastFailureText()});
    // ExecuteIndirect resets the slice constants. The next pipeline selects its own heap.
    context->graphicsDrawState.rootsDirty = true;
    return {};
}

mcdr::Result<void> copyTerrainVisibilityCounts(CommandContext* ctx, void* opaqueBatch,
                                               Dx12Object* destination, uint64_t offset) {
    const auto handle = lookupTerrainBatch(opaqueBatch);
    if (!ctx || !ctx->listOpen || !handle || handle->layer.outputs ||
        handle->batch->recordingIdentity != ctx->recordingIdentity ||
        !destination || !destination->resource || destination->kind != Dx12Object::Kind::Buffer ||
        destination->heapType != D3D12_HEAP_TYPE_READBACK || destination->size < 8 || offset > static_cast<
            uint64_t>(destination->size - 8))
        return mcdr::err("terrain.counts", "Invalid terrain counter readback");
    auto* visible = handle->batch->visible.Get();
    if (auto r = transitionResourceRange(ctx, visible, 0, 1, D3D12_RESOURCE_STATE_COMMON,
                                         D3D12_RESOURCE_STATE_COPY_SOURCE); !r)
        return r;
    ctx->recordingLeases[ctx->currentListSlot].push_back(
        std::make_shared<ComPtr<ID3D12Resource>>(destination->resource));
    frame_calls::record(FrameCall::CopyReadbackBufferRegions);
    frame_calls::record(FrameCall::CopyReadbackBufferBytes, 8);
    ctx->commandList->CopyBufferRegion(destination->resource.Get(), offset, visible, 0, 8);
    return transitionResourceRange(ctx, visible, 0, 1, D3D12_RESOURCE_STATE_COMMON,
                                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}

void destroyTerrainBatch(void* batch) {
    if (TerrainBatchHandles::belongsToRecordingThread(batch)) {
        if (terrainBatchOwner) recordingThreadTerrainBatches.release(batch, terrainBatchOwner);
        return;
    }
    TerrainBatchHandle released;
    {
        const std::scoped_lock lock(legacyTerrainBatchMutex);
        released = legacyTerrainBatches.release(batch);
    }
}

}
