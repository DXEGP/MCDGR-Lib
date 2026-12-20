module;

#include "_d3d12_module_prelude.h"

export module mcdr.d3d12.mesh;

import mcdr.d3d12.device;
import mcdr.error;

export namespace d3d12_mc {

using Microsoft::WRL::ComPtr;

struct MeshPipelineDesc {
    uint32_t pushConstantBytes = 0;
    std::vector<uint8_t> asDxil;
    std::vector<uint8_t> msDxil;
    std::vector<uint8_t> psDxil;

    int colorCount = 0;
    std::vector<PipelineDesc::ColorTarget> colorTargets;
    bool hasDepth = false;
    bool rasterMotion = false;
    int depthFormat = 0;
    bool depthWrite = false;
    int depthCompareOp = 0;
    bool cullEnabled = false;
    int polygonMode = 0;
    std::vector<PipelineDesc::Binding> bindings;
};

mcdr::Result<void*> createMeshPipeline(const MeshPipelineDesc& desc);

mcdr::Result<void*> createMeshPipeline(const MeshPipelineDesc& desc, uint64_t externalRootSignature);

enum class MeshRootLayout { Standard, GeometryTable, VisiblePage, VisibleLayer };

mcdr::Result<uint64_t> createMeshRootSignature(const std::vector<PipelineDesc::Binding>& bindings,
                                               MeshRootLayout layout, uint32_t pushConstantBytes = 0);
void releaseMeshRootSignature(uint64_t rootSignature);

bool meshPipelineSupported(std::string* why);

mcdr::Result<void> dispatchMesh(void* ctx, int x, int y, int z);

enum class TerrainEntryRecords { SinglePage, PageGroup, PageTable, DirectHeap, DirectHeapLayer, CompactLayer };

enum class TerrainCandidateLayout { Sections, Regions, ResidentRegions };

inline constexpr uint32_t maxTerrainWorkGraphBatches = 4;
inline constexpr uint32_t maxTerrainWorkGraphLayerPages = 65535;
inline constexpr uint32_t terrainPageMetadataRegister = 18;
inline constexpr uint32_t terrainLayerCommandBytes = 5u * sizeof(uint32_t);

enum class TerrainPageSubmission { Batches, Layer, IndirectLayer };

struct TerrainProgramDescription {
    const void* nodes;
    size_t nodesBytes;
    const void* initialize;
    size_t initializeBytes;
    const void* finalize;
    size_t finalizeBytes;
    const uint32_t* uniformRegisters;
    uint32_t uniformCount;
    uint64_t budget;
    const void* reduceDepth = nullptr;
    size_t reduceDepthBytes = 0;
    TerrainEntryRecords entryRecords = TerrainEntryRecords::SinglePage;
    TerrainCandidateLayout candidateLayout = TerrainCandidateLayout::Sections;
};

struct TerrainBatchInputs {
    void* const* buffers;
    const uint64_t* offsets;
    const uint64_t* lengths;
    uint32_t bindingCount;
    const uint32_t* sectionCounts;
    const uint32_t* meshletCapacities;
    uint32_t batchCount;
    uint64_t layerScope;
    TerrainPageSubmission submission;
    void* const* vertexBuffers = nullptr;
    const uint64_t* vertexOffsets = nullptr;
    const uint64_t* vertexLengths = nullptr;
    uint32_t sharedPrefix = 0;
};

struct TerrainLayerReuse {
    uint64_t producerScope;
    void* globals;
    uint64_t globalsOffset;
    uint64_t globalsBytes;
    void* const* vertexBuffers;
    const uint64_t* vertexOffsets;
    const uint64_t* vertexLengths;
    uint32_t pageCount;
};

mcdr::Result<void*> tryReuseTerrainLayer(void* context, void* program, const TerrainLayerReuse& inputs);
mcdr::Result<void*> createTerrainWorkGraph(const TerrainProgramDescription& description);
void destroyTerrainWorkGraph(void* program);
mcdr::Result<void> prepareTerrainWorkGraph(void* context, void* program,
                                           const TerrainBatchInputs& inputs, void** outBatches);
mcdr::Result<void> drawTerrainWorkGraph(void* context, void* batch,
                                        void* vertexBuffer, uint64_t vertexOffset, uint64_t vertexBytes = 0);
mcdr::Result<void> drawTerrainWorkGraphLayer(void* context, void* batch);
mcdr::Result<void> copyTerrainVisibilityCounts(CommandContext* context, void* batch, Dx12Object* destination,
                                               uint64_t offset);
void destroyTerrainBatch(void* batch);

}
