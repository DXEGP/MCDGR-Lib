module;

#include "_d3d12_module_prelude.h"
#include <algorithm>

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
constexpr uint32_t terrainPageTableSpace = 1;
constexpr uint32_t depthReductionTile = 8;
constexpr uint32_t depthLevelsPerDispatch = 4;
constexpr uint32_t legacyDepthRootConstants = 8;
constexpr uint32_t depthRootConstants = legacyDepthRootConstants + 1;

struct alignas(16) TerrainPageEntryRecord {
    uint32_t gridX, gridY, gridZ, sectionCount, meshletCapacity, pageIndex;
    uint32_t reserved[2]{};
};
static_assert(sizeof(TerrainPageEntryRecord) == 32);
constexpr uint32_t singlePageRecordBytes = offsetof(TerrainPageEntryRecord, meshletCapacity);

struct TerrainPrepareScratch {
    std::vector<vanilla::PassResourceUse> declarations;
    std::vector<TerrainPageEntryRecord> records;
    std::vector<D3D12_RESOURCE_BARRIER> initializationBarriers;
};

thread_local TerrainPrepareScratch terrainPrepareScratch;

struct TerrainBatch {
    ComPtr<ID3D12Resource> visible;
    ComPtr<ID3D12Resource> arguments;
    uint64_t visibleBytes = 0;
    uint64_t argumentBytes = 0;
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

struct TerrainDepthPyramid {
    ComPtr<ID3D12Resource> buffer;
    uint64_t bytes = 0;
    uint64_t scope = 0;
    ID3D12Resource* depth = nullptr;
    std::weak_ptr<const void> recording;
};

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
    std::vector<std::shared_ptr<TerrainDepthPyramid>> depthPool;
    void* graph = nullptr;
    uint32_t uniformCount = 0;
    uint32_t batchCapacity = 1;
    uint32_t recordBytes = singlePageRecordBytes;
    TerrainEntryRecords entryRecords = TerrainEntryRecords::SinglePage;
    uint64_t budget = 0;
    uint64_t allocated = 0;
    uint64_t depthBytes = 0;
    std::vector<std::shared_ptr<TerrainBatch>> batches;
    std::vector<IndirectSignature> signatures;

    ~TerrainProgram() { mcdr::workgraph::destroyProgram(graph); }
};

struct TerrainProgramHandle { std::shared_ptr<TerrainProgram> program; };
struct TerrainBatchHandle {
    std::shared_ptr<TerrainProgram> program;
    std::shared_ptr<TerrainBatch> batch;
};
struct TerrainRecordingLease {
    std::shared_ptr<TerrainProgram> program;
    std::vector<std::shared_ptr<TerrainBatch>> batches;
    std::shared_ptr<TerrainDepthPyramid> depth;
};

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
    const HRESULT result = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE,
        &description, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&resource));
    if (FAILED(result)) return mcdr::err("terrain.allocate", "Terrain output allocation failed");
    return resource;
}

void terrainUavBarrier(CommandContext& context, ID3D12Resource* resource) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    barrier.UAV.pResource = resource;
    context.commandList->ResourceBarrier(1, &barrier);
}

mcdr::Result<std::shared_ptr<TerrainDepthPyramid>> recordDepthPyramid(CommandContext& ctx, TerrainProgram& program, uint64_t scope) {
    auto* depth = ctx.activeDepthTarget;
    if (!scope || !depth || depth->dxgiFormat != DXGI_FORMAT_D32_FLOAT || !ctx.inRenderPass || !ctx.graphicsDrawState.viewportValid)
        return nullptr;
    const auto desc = depth->resource->GetDesc();
    const auto vp = ctx.graphicsDrawState.viewport;
    if (desc.SampleDesc.Count != 1 || desc.DepthOrArraySize != 1 || desc.MipLevels != 1 ||
        vp.TopLeftX != 0 || vp.TopLeftY != 0 || vp.Width != static_cast<float>(desc.Width) || vp.Height != static_cast<float>(desc.Height) ||
        vp.MinDepth != 0 || vp.MaxDepth != 1) return nullptr;
    for (auto& item : program.depthPool) if (item->scope == scope && item->depth == depth->resource.Get() && item->recording.lock() == ctx.recordingIdentity) return item;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    program.device->GetCopyableFootprints(&desc, 0, 1, 512, &footprint, nullptr, nullptr, nullptr);
    const UINT width = static_cast<UINT>(desc.Width), height = desc.Height, pitch = footprint.Footprint.RowPitch;
    uint64_t bytes = 512ull + uint64_t(pitch) * height;
    for (UINT w = width, h = height;;) {
        w = (w + 1) / 2; h = (h + 1) / 2;
        bytes += uint64_t(w) * h * 4;
        if (w == 1 && h == 1) break;
    }
    const uint64_t depthBudget = program.budget / 4;
    if (bytes > UINT_MAX || bytes > depthBudget) return nullptr;
    std::shared_ptr<TerrainDepthPyramid> target;
    for (auto& item : program.depthPool) if (item.use_count() == 1 && item->bytes >= bytes) { target = item; break; }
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
        target->buffer = *resource; target->bytes = bytes;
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
    if (auto r = transition(depth->resource.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE); !r) return std::unexpected(r.error());
    D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
    src.pResource = depth->resource.Get(); src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.pResource = buffer; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = footprint;
    ctx.commandList->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    if (auto r = transition(depth->resource.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE); !r) return std::unexpected(r.error());
    auto rtvs = ctx.activePassRtvs;
    if (ctx.additionalColorTarget) rtvs.push_back(ctx.additionalColorRtv);
    if (ctx.rasterMotionSelected) rtvs.push_back(ctx.activeMotionRtv);
    const UINT bound = ctx.activePassBoundColorCount == 0 ? 0 : static_cast<UINT>(rtvs.size());
    ctx.commandList->OMSetRenderTargets(bound, bound ? rtvs.data() : nullptr, FALSE, &ctx.activePassDsv);
    if (auto r = transition(buffer, D3D12_RESOURCE_STATE_UNORDERED_ACCESS); !r) return std::unexpected(r.error());
    ctx.commandList->SetComputeRootSignature(program.depthRoot.Get());
    ctx.commandList->SetPipelineState(program.reduceDepth.Get());
    ctx.cachedPso = nullptr;
    ctx.commandList->SetComputeRootUnorderedAccessView(1, buffer->GetGPUVirtualAddress());
    const bool grouped = program.entryRecords == TerrainEntryRecords::PageTable;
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
        ctx.commandList->SetComputeRoot32BitConstants(0, grouped ? depthRootConstants : legacyDepthRootConstants, constants, 0);
        ctx.commandList->Dispatch(dispatchWidth, dispatchHeight, 1);
        terrainUavBarrier(ctx, buffer);
    } while (w > 1 || h > 1);
    if (auto r = transition(buffer, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); !r) return std::unexpected(r.error());
    target->scope = scope;
    target->depth = depth->resource.Get();
    target->recording = ctx.recordingIdentity;
    return target;
}

mcdr::Result<std::shared_ptr<TerrainBatch>> acquireTerrainBatch(TerrainProgram& program,
    uint64_t visibleBytes, uint64_t argumentBytes) {
    std::shared_ptr<TerrainBatch>* best = nullptr;
    for (auto& batch : program.batches) {
        if (batch.use_count() == 1 && batch->visibleBytes >= visibleBytes &&
            batch->argumentBytes >= argumentBytes && (!best || batch->visibleBytes < (*best)->visibleBytes)) {
            best = &batch;
        }
    }
    if (best) return *best;
    const uint64_t minimum = visibleBytes + argumentBytes;
    if (minimum > program.budget) return mcdr::err("terrain.allocate", "Terrain output exceeds the configured budget");
    for (auto it = program.batches.begin(); program.allocated > program.budget - minimum && it != program.batches.end();) {
        if (it->use_count() != 1) { ++it; continue; }
        program.allocated -= (*it)->visibleBytes + (*it)->argumentBytes;
        it = program.batches.erase(it);
    }
    if (program.allocated > program.budget - minimum) {
        return mcdr::err("terrain.allocate", "In-flight terrain outputs exceed the configured budget");
    }
    constexpr uint64_t alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    const auto rounded = (visibleBytes + alignment - 1) / alignment * alignment;
    if (rounded <= program.budget - program.allocated - argumentBytes) visibleBytes = rounded;
    const uint64_t required = visibleBytes + argumentBytes;
    auto visible = terrainBuffer(program.device.Get(), visibleBytes);
    if (!visible) return std::unexpected<mcdr::Error>(visible.error());
    auto arguments = terrainBuffer(program.device.Get(), argumentBytes);
    if (!arguments) return std::unexpected<mcdr::Error>(arguments.error());
    auto batch = std::make_shared<TerrainBatch>();
    batch->visible = *visible;
    batch->arguments = *arguments;
    batch->visibleAddress = batch->visible->GetGPUVirtualAddress();
    batch->argumentAddress = batch->arguments->GetGPUVirtualAddress();
    batch->visibleBytes = visibleBytes;
    batch->argumentBytes = argumentBytes;
    program.allocated += required;
    program.batches.push_back(batch);
    return batch;
}

struct TerrainPageTables {
    uint64_t reads;
    uint64_t writes;
};

mcdr::Result<TerrainPageTables> bindTerrainPageTables(CommandContext& context, ID3D12Device& device,
    const TerrainBatchInputs& inputs, const TerrainRecordingLease& lease) {
    const UINT count = inputs.batchCount;
    auto table = allocateDrawDescriptors(&context, count * pageGraphBindingCount);
    if (!table) return std::unexpected<mcdr::Error>(table.error());
    restoreDrawHeap(&context);
    const SIZE_T increment = device.GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto read = table->cpu;
    D3D12_CPU_DESCRIPTOR_HANDLE write{read.ptr + increment * count * 2u};
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R32_TYPELESS;
    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_R32_TYPELESS;
    uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    const uint32_t atlasIndex = inputs.bindingCount - 1u;
    for (uint32_t page = 0; page < count; ++page) {
        const uint32_t atlas = page * inputs.bindingCount + atlasIndex;
        for (const uint32_t index : {atlas - 1u, atlas}) {
            auto* object = static_cast<Dx12Object*>(inputs.buffers[index]);
            srv.Buffer.FirstElement = inputs.offsets[index] / 4u;
            srv.Buffer.NumElements = static_cast<UINT>(inputs.lengths[index] / 4u);
            device.CreateShaderResourceView(object->resource.Get(), &srv, read);
            read.ptr += increment;
        }
        const auto& batch = lease.batches[page];
        uav.Buffer.NumElements = static_cast<UINT>(batch->visibleBytes / 4u);
        device.CreateUnorderedAccessView(batch->visible.Get(), nullptr, &uav, write);
        write.ptr += increment;
    }
    return TerrainPageTables{table->gpu.ptr, table->gpu.ptr + increment * count * 2u};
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
    program->entryRecords = description.entryRecords;
    const bool table = description.entryRecords == TerrainEntryRecords::PageTable;
    if (table && deviceContext().caps.resourceBindingTier < D3D12_RESOURCE_BINDING_TIER_3) {
        return mcdr::err("terrain.create", "Terrain descriptor tables require Resource Binding Tier 3");
    }
    if (description.entryRecords == TerrainEntryRecords::PageGroup) {
        const uint32_t commonBindings = description.uniformCount + 1u + (description.reduceDepth ? 1u : 0u);
        program->batchCapacity = std::min(maxTerrainWorkGraphBatches,
            (maxGraphRootBindings - commonBindings) / pageGraphBindingCount);
        program->recordBytes = sizeof(TerrainPageEntryRecord);
    } else if (table) {
        program->batchCapacity = maxTerrainWorkGraphLayerPages;
        program->recordBytes = sizeof(TerrainPageEntryRecord);
    }
    std::vector<mcdr::workgraph::RootBinding> bindings;
    bindings.reserve(description.uniformCount + 2u + (table ? 2u : program->batchCapacity * pageGraphBindingCount));
    for (uint32_t index = 0; index < description.uniformCount; ++index) {
        const uint32_t shaderRegister = description.uniformRegisters[index];
        if (shaderRegister == 8 || shaderRegister == 9 || shaderRegister > 63 ||
            std::any_of(bindings.begin(), bindings.end(), [shaderRegister](const auto& binding) {
                return binding.shaderRegister == shaderRegister;
            })) return mcdr::err("terrain.create", "Invalid or duplicate terrain uniform register");
        bindings.push_back({0, shaderRegister, 0});
    }
    bindings.push_back({0, 8, 0});
    if (table) {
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
    mcdr::workgraph::ProgramDescription graphDescription{description.nodes, description.nodesBytes,
        L"Terrain", L"SectionEntry", 0, program->recordBytes, bindings.data(), static_cast<uint32_t>(bindings.size()),
        description.budget};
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
        depthParams[0].Constants.Num32BitValues = program->entryRecords == TerrainEntryRecords::PageTable ?
            depthRootConstants : legacyDepthRootConstants;
        depthParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        rootDescription.NumParameters = 2; rootDescription.pParameters = depthParams;
        serialized.Reset(); errors.Reset();
        if (FAILED(D3D12SerializeRootSignature(&rootDescription, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, &errors)) ||
            FAILED(program->device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(&program->depthRoot))))
            return mcdr::err("terrain.create", "Depth pyramid root signature creation failed");
        pipeline.pRootSignature = program->depthRoot.Get();
        pipeline.CS = {description.reduceDepth, description.reduceDepthBytes};
        if (FAILED(program->device->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(&program->reduceDepth))))
            return mcdr::err("terrain.create", "Depth pyramid PSO creation failed");
    }
    return static_cast<void*>(new TerrainProgramHandle{std::move(program)});
}

void destroyTerrainWorkGraph(void* program) {
    delete static_cast<TerrainProgramHandle*>(program);
}

mcdr::Result<void> prepareTerrainWorkGraph(void* opaqueContext, void* opaqueProgram,
    const TerrainBatchInputs& inputs, void** outBatches) {
    auto* context = static_cast<CommandContext*>(opaqueContext);
    auto* handle = static_cast<TerrainProgramHandle*>(opaqueProgram);
    if (!context || !context->listOpen || !context->commandList || !handle || !inputs.buffers ||
        !inputs.offsets || !inputs.lengths || !inputs.sectionCounts || !inputs.meshletCapacities || !outBatches ||
        inputs.bindingCount != handle->program->uniformCount + 3 || inputs.batchCount == 0 ||
        inputs.batchCount > handle->program->batchCapacity ||
        handle->program->device.Get() != deviceContext().device.Get()) {
        return mcdr::err("terrain.prepare", "Invalid terrain context or batch bindings");
    }
    const uint64_t resourceVersion = vanilla::frozenResourceVersion(opaqueContext);
    if (resourceVersion == 0) return mcdr::err("terrain.prepare", "No frozen vanilla resource version");

    auto& program = *handle->program;
    const bool table = program.entryRecords == TerrainEntryRecords::PageTable;
    if (table != (inputs.submission == TerrainPageSubmission::Layer))
        return mcdr::err("terrain.prepare", "Terrain submission does not match program record layout");
    const uint32_t globalsIndex = program.uniformCount;
    const uint32_t candidatesIndex = globalsIndex + 1;
    const uint32_t atlasIndex = globalsIndex + 2;
    const uint64_t globalsMinBytes = program.reduceDepth ? 48ull : 32ull;
    auto& [declarations, records, initializationBarriers] = terrainPrepareScratch;
    declarations.clear();
    declarations.reserve(program.uniformCount + 5u * inputs.batchCount + 1u);
    std::array<uint64_t, maxGraphRootBindings> graphAddresses{};
    records.clear();
    records.reserve(inputs.batchCount);
    std::vector<std::unique_ptr<TerrainBatchHandle>> handles;
    handles.reserve(inputs.batchCount);
    initializationBarriers.resize(inputs.batchCount);
    auto lease = std::make_shared<TerrainRecordingLease>();
    lease->program = handle->program;
    lease->batches.reserve(inputs.batchCount);

    for (uint32_t page = 0; page < inputs.batchCount; ++page) {
        const auto first = page * inputs.bindingCount;
        const auto* buffers = inputs.buffers + first;
        const auto* offsets = inputs.offsets + first;
        const auto* lengths = inputs.lengths + first;
        const uint32_t sectionCount = inputs.sectionCounts[page];
        const uint32_t meshletCapacity = inputs.meshletCapacities[page];
        if (sectionCount == 0 || sectionCount > 65535u * 64u ||
            meshletCapacity == 0 || meshletCapacity > UINT32_MAX - meshletsPerIndirectSlot + 1u) {
            return mcdr::err("terrain.prepare", "Invalid terrain candidate count");
        }
        const uint64_t visibleBytes = 32ull + sectionCount * 32ull + meshletCapacity * 8ull;
        if (visibleBytes > INT_MAX) return mcdr::err("terrain.prepare", "Terrain visible table exceeds 2 GB");
        if (lengths[globalsIndex] < globalsMinBytes || lengths[candidatesIndex] < sectionCount * 40ull ||
            lengths[atlasIndex] < 16 || lengths[atlasIndex] % 16 != 0) {
            return mcdr::err("terrain.prepare", "Terrain input schema does not match buffer lengths");
        }
        if (page != 0 && (!std::equal(buffers, buffers + globalsIndex, inputs.buffers) ||
            !std::equal(offsets, offsets + globalsIndex, inputs.offsets) ||
            !std::equal(lengths, lengths + globalsIndex, inputs.lengths))) {
            return mcdr::err("terrain.prepare", "Terrain pages must share uniform slices");
        }

        const uint32_t pageGraphBinding = globalsIndex + 1u + page * pageGraphBindingCount;
        D3D12_GPU_VIRTUAL_ADDRESS globalsAddress = 0;
        D3D12_GPU_VIRTUAL_ADDRESS atlasAddress = 0;
        for (uint32_t index = page == 0 ? 0u : globalsIndex; index < inputs.bindingCount; ++index) {
            auto* buffer = static_cast<Dx12Object*>(buffers[index]);
            const bool constant = index <= globalsIndex;
            if (!buffer || buffer->kind != Dx12Object::Kind::Buffer || !buffer->resource || buffer->size < 0 ||
                buffer->heapType == D3D12_HEAP_TYPE_READBACK || offsets[index] > static_cast<uint64_t>(buffer->size) ||
                lengths[index] > static_cast<uint64_t>(buffer->size) - offsets[index] || lengths[index] == 0) {
                return mcdr::err("terrain.prepare", "Invalid terrain raw buffer or uniform range");
            }
            const auto address = buffer->resource->GetGPUVirtualAddress() + offsets[index];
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
                if (!table) graphAddresses[pageGraphBinding + index - candidatesIndex] = address;
            }
            const auto requested = constant ? D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER :
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            const auto required = buffer->heapType == D3D12_HEAP_TYPE_UPLOAD ?
                D3D12_RESOURCE_STATE_GENERIC_READ : requested;
            declarations.push_back({buffer, resourceVersion, 0, 1,
                vanilla::ResourceAccess::Read, static_cast<uint32_t>(required)});
        }

        const uint32_t slots = (meshletCapacity + meshletsPerIndirectSlot - 1u) / meshletsPerIndirectSlot;
        auto acquired = acquireTerrainBatch(program, visibleBytes, slots * 16ull);
        if (!acquired) return std::unexpected<mcdr::Error>(acquired.error());
        auto& batch = *acquired;
        batch->atlasObject = static_cast<Dx12Object*>(buffers[atlasIndex]);
        batch->globalsObject = static_cast<Dx12Object*>(buffers[globalsIndex]);
        batch->atlasAddress = atlasAddress;
        batch->globalsAddress = globalsAddress;
        batch->slots = slots;
        batch->fence = context->fence.Get();
        batch->serial = context->fenceValue + 1;
        batch->resourceVersion = resourceVersion;
        batch->recordingIdentity = context->recordingIdentity;
        lease->batches.push_back(batch);
        handles.push_back(std::make_unique<TerrainBatchHandle>(TerrainBatchHandle{handle->program, batch}));
        records.push_back({(sectionCount + 63u) / 64u, 1, 1, sectionCount, meshletCapacity, page});
        if (!table) graphAddresses[pageGraphBinding + 2u] = batch->visibleAddress;
        initializationBarriers[page].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        initializationBarriers[page].UAV.pResource = batch->visible.Get();

        declarations.push_back({nullptr, resourceVersion, 0, 1, vanilla::ResourceAccess::Uav,
            static_cast<uint32_t>(D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
            static_cast<uint32_t>(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
            vanilla::ExternalResourceState::Tracked, batch->visible.Get(), D3D12_RESOURCE_STATE_COMMON});
        declarations.push_back({nullptr, resourceVersion, 0, 1, vanilla::ResourceAccess::Uav,
            static_cast<uint32_t>(D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
            static_cast<uint32_t>(D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT),
            vanilla::ExternalResourceState::Tracked, batch->arguments.Get(), D3D12_RESOURCE_STATE_COMMON});
    }

    const uint32_t firstPageBinding = globalsIndex + 1u;
    uint32_t addressCount = firstPageBinding;
    if (table) {
        auto pageTables = bindTerrainPageTables(*context, *program.device.Get(), inputs, *lease);
        if (!pageTables) return std::unexpected(pageTables.error());
        graphAddresses[addressCount++] = pageTables->reads;
        graphAddresses[addressCount++] = pageTables->writes;
    } else {
        // Absent pages have no records, but their root descriptors still require valid addresses.
        for (uint32_t page = inputs.batchCount; page < program.batchCapacity; ++page) {
            const uint32_t pageBinding = firstPageBinding + page * pageGraphBindingCount;
            std::copy_n(graphAddresses.data() + firstPageBinding, pageGraphBindingCount, graphAddresses.data() + pageBinding);
        }
        addressCount += program.batchCapacity * pageGraphBindingCount;
    }
    const auto failRecording = [&](const mcdr::Error& error) -> mcdr::Result<void> {
        vanilla::failRasterInputPass(opaqueContext);
        return std::unexpected<mcdr::Error>(error);
    };
    if (program.reduceDepth) {
        auto depth = recordDepthPyramid(*context, program, inputs.layerScope);
        if (!depth) return failRecording(depth.error());
        lease->depth = *depth;
        if (lease->depth) declarations.push_back({nullptr, resourceVersion, 0, 1, vanilla::ResourceAccess::Read,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, UINT32_MAX, vanilla::ExternalResourceState::Tracked,
            lease->depth->buffer.Get(), D3D12_RESOURCE_STATE_COMMON});
        graphAddresses[addressCount++] = lease->depth ?
            lease->depth->buffer->GetGPUVirtualAddress() : graphAddresses[globalsIndex] + 32u;
    }

    context->recordingLeases[context->currentListSlot].push_back(lease);
    vanilla::DeclaredPassToken* token = nullptr;
    if (vanilla::beginDeclaredPass(opaqueContext, 1, declarations.data(), static_cast<uint32_t>(declarations.size()), 0, &token) != 1) {
        vanilla::failRasterInputPass(opaqueContext);
        return mcdr::err("terrain.prepare", vanilla::lastFailureText());
    }
    const auto bindArguments = [&](const TerrainBatch& batch) {
        context->commandList->SetComputeRootConstantBufferView(0, batch.globalsAddress);
        context->commandList->SetComputeRootUnorderedAccessView(1, batch.visibleAddress);
        context->commandList->SetComputeRootUnorderedAccessView(2, batch.argumentAddress);
    };
    context->cachedPso = nullptr;
    context->commandList->SetComputeRootSignature(program.root.Get());
    context->commandList->SetPipelineState(program.initialize.Get());
    for (uint32_t page = 0; page < inputs.batchCount; ++page) {
        bindArguments(*lease->batches[page]);
        context->commandList->Dispatch(1, 1, 1);
    }
    context->commandList->ResourceBarrier(inputs.batchCount, initializationBarriers.data());

    auto dispatched = mcdr::workgraph::dispatch(context, program.graph, records.data(), inputs.batchCount,
        program.recordBytes, graphAddresses.data(), addressCount);
    if (!dispatched) return failRecording(dispatched.error());

    context->commandList->SetComputeRootSignature(program.root.Get());
    context->commandList->SetPipelineState(program.finalize.Get());
    for (uint32_t page = 0; page < inputs.batchCount; ++page) {
        const auto& batch = *lease->batches[page];
        bindArguments(batch);
        context->commandList->Dispatch((batch.slots + 63u) / 64u, 1, 1);
    }
    for (uint32_t page = 0; page < inputs.batchCount; ++page) {
        const auto& batch = *lease->batches[page];
        if (const auto transitioned = transitionResourceRange(context, batch.visible.Get(), 0, 1,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); !transitioned) {
            return failRecording(transitioned.error());
        }
        if (const auto transitioned = transitionResourceRange(context, batch.arguments.Get(), 0, 1,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT); !transitioned) {
            return failRecording(transitioned.error());
        }
    }
    if (vanilla::finishDeclaredPass(opaqueContext, token) != 1) {
        vanilla::failRasterInputPass(opaqueContext);
        return mcdr::err("terrain.prepare", vanilla::lastFailureText());
    }
    for (uint32_t page = 0; page < inputs.batchCount; ++page) outBatches[page] = handles[page].release();
    return {};
}

mcdr::Result<void> drawTerrainWorkGraph(void* opaqueContext, void* opaqueBatch,
    void* opaqueVertexBuffer, uint64_t vertexOffset, uint64_t vertexBytes) {
    auto* context = static_cast<CommandContext*>(opaqueContext);
    auto* handle = static_cast<TerrainBatchHandle*>(opaqueBatch);
    auto* vertex = static_cast<Dx12Object*>(opaqueVertexBuffer);
    if (!context || !context->listOpen || !context->inRenderPass || !handle ||
        !context->currentPipeline || !context->currentPipeline->isMesh ||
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
        if (FAILED(result)) return failDraw(mcdr::err("terrain.draw", "Terrain indirect command signature creation failed"));
        signature = created.Get();
        handle->program->signatures.push_back({pipeline->rootSignature, std::move(created), baseParameter});
    }
    if (const auto collected = collectGraphicsInputs(opaqueContext, false, nullptr); !collected) {
        return failDraw(std::unexpected(collected.error()));
    }
    const auto vertexState = vertex->heapType == D3D12_HEAP_TYPE_UPLOAD
        ? D3D12_RESOURCE_STATE_GENERIC_READ
        : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    const auto globalsState = batch.globalsObject->heapType == D3D12_HEAP_TYPE_UPLOAD
        ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
    const auto atlasState = batch.atlasObject->heapType == D3D12_HEAP_TYPE_UPLOAD
        ? D3D12_RESOURCE_STATE_GENERIC_READ
        : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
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
        UINT32_MAX, vanilla::ExternalResourceState::Tracked, batch.visible.Get(), D3D12_RESOURCE_STATE_COMMON});
    declarations.push_back({nullptr, batch.resourceVersion, 0, 1, vanilla::ResourceAccess::Read,
        static_cast<uint32_t>(D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT),
        UINT32_MAX, vanilla::ExternalResourceState::Tracked, batch.arguments.Get(), D3D12_RESOURCE_STATE_COMMON});
    for (const auto& range : context->graphicsInputRanges) {
        declarations.push_back({range.owner ? nullptr : range.object, batch.resourceVersion, range.firstSubresource,
            range.subresourceCount, static_cast<vanilla::ResourceAccess>(range.access), range.state,
            UINT32_MAX,vanilla::ExternalResourceState::Tracked,
            range.owner ? range.object->resource.Get() : nullptr,
            static_cast<uint32_t>(range.object->heapType==D3D12_HEAP_TYPE_UPLOAD ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COMMON)});
    }
    vanilla::DeclaredPassToken* token = nullptr;
    if (vanilla::beginDeclaredPass(opaqueContext, 2, declarations.data(),
            static_cast<uint32_t>(declarations.size()), 0, &token) != 1) {
        return failDraw(mcdr::err("terrain.draw", vanilla::lastFailureText()));
    }
    auto* graphicsPso = context->graphicsHasDepth ? pipeline->withDepth.Get() : pipeline->withoutDepth.Get();
    if (!graphicsPso) graphicsPso = pipeline->withDepth.Get();
    if (!graphicsPso) {
        return failDraw(mcdr::err("terrain.draw", "Terrain graphics pipeline state is unavailable after Work Graph preparation"));
    }
    if (context->cachedPso != graphicsPso) {
        context->commandList->SetPipelineState(graphicsPso);
        context->cachedPso = graphicsPso;
    }
    const auto vertexAddress = vertex->resource->GetGPUVirtualAddress() + vertexOffset;
    const UINT segmentParam = pipeline->segmentParam;
    const UINT geometryParam = pipeline->geometryParam;
    if (context->submissionFailed.load() || context->recordingFailed.load()) {
        context->recordingFailed.store(true, std::memory_order_release);
        return failDraw(mcdr::err("terrain.draw", "Terrain recording failed before drawing"));
    }
    context->commandList->SetGraphicsRootConstantBufferView(segmentParam, batch.globalsAddress);
    context->commandList->SetGraphicsRootShaderResourceView(geometryParam, vertexAddress);
    context->commandList->SetGraphicsRootShaderResourceView(geometryParam + 1, batch.visibleAddress);
    context->commandList->SetGraphicsRootShaderResourceView(geometryParam + 2, batch.atlasAddress);
    context->commandList->ExecuteIndirect(signature, batch.slots, batch.arguments.Get(), 0, nullptr, 0);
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

mcdr::Result<void> copyTerrainVisibilityCounts(CommandContext* ctx, void* opaqueBatch, Dx12Object* destination, uint64_t offset) {
    auto* handle = static_cast<TerrainBatchHandle*>(opaqueBatch);
    if (!ctx || !ctx->listOpen || !handle || handle->batch->recordingIdentity != ctx->recordingIdentity ||
        !destination || !destination->resource || destination->kind != Dx12Object::Kind::Buffer ||
        destination->heapType != D3D12_HEAP_TYPE_READBACK || destination->size < 8 || offset > uint64_t(destination->size - 8))
        return mcdr::err("terrain.counts", "Invalid terrain counter readback");
    auto* visible = handle->batch->visible.Get();
    if (auto r = transitionResourceRange(ctx, visible, 0, 1, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE); !r) return r;
    ctx->recordingLeases[ctx->currentListSlot].push_back(std::make_shared<ComPtr<ID3D12Resource>>(destination->resource));
    ctx->commandList->CopyBufferRegion(destination->resource.Get(), offset, visible, 0, 8);
    return transitionResourceRange(ctx, visible, 0, 1, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}

void destroyTerrainBatch(void* batch) {
    delete static_cast<TerrainBatchHandle*>(batch);
}

}
