#include "_d3d12_module_prelude.h"
#include "d3d12_frame_calls.h"
#include <algorithm>
#include <limits>
#include <span>

import mcdr.d3d12.device;
import mcdr.d3d12.mesh;
import mcdr.render.vanilla;
import mcdr.error;

namespace {

std::string hrHex(HRESULT hr) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "0x%08X", static_cast<unsigned>(hr));
    return std::string(buf);
}

D3D12_COMPARISON_FUNC toCompare(int op) {
    switch (op) {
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

D3D12_BLEND meshBlendFactor(uint8_t f) {
    constexpr D3D12_BLEND factors[] = {
        D3D12_BLEND_BLEND_FACTOR, D3D12_BLEND_BLEND_FACTOR, D3D12_BLEND_DEST_ALPHA,
        D3D12_BLEND_DEST_COLOR, D3D12_BLEND_ONE, D3D12_BLEND_INV_BLEND_FACTOR,
        D3D12_BLEND_INV_BLEND_FACTOR, D3D12_BLEND_INV_DEST_ALPHA, D3D12_BLEND_INV_DEST_COLOR,
        D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_INV_SRC_COLOR, D3D12_BLEND_SRC_ALPHA,
        D3D12_BLEND_SRC_ALPHA_SAT, D3D12_BLEND_SRC_COLOR, D3D12_BLEND_ZERO};
    return f < 15 ? factors[f] : D3D12_BLEND_ONE;
}

D3D12_BLEND_OP meshBlendOp(uint8_t op) {
    return op < 5 ? static_cast<D3D12_BLEND_OP>(D3D12_BLEND_OP_ADD + op) : D3D12_BLEND_OP_ADD;
}

D3D12_STATIC_SAMPLER_DESC makeStaticSampler(uint8_t reg) {
    D3D12_STATIC_SAMPLER_DESC s;
    s.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    s.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    s.AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    s.MipLODBias = 0.0f;
    s.MaxAnisotropy = 1;
    s.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    s.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
    s.MinLOD = 0.0f;
    s.MaxLOD = D3D12_FLOAT32_MAX;
    s.ShaderRegister = reg;
    s.RegisterSpace = 0;
    s.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    return s;
}

#pragma warning(push)
#pragma warning(disable : 4324)
template <D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type, typename Payload>
struct alignas(void*) Subobject {
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = Type;
    Payload payload{};
};
#pragma warning(pop)

using StreamRenderTargets = D3D12_RT_FORMAT_ARRAY;

void appendSubobjects(std::vector<unsigned char>&) {
}

template <typename T, typename... Rest>
void appendSubobjects(std::vector<unsigned char>& bytes, const T& first, const Rest&... rest) {
    const size_t at = bytes.size();
    bytes.resize(at + sizeof(T));
    std::memcpy(bytes.data() + at, &first, sizeof(T));
    appendSubobjects(bytes, rest...);
}

DXGI_FORMAT depthStencilFormat(const d3d12_mc::MeshPipelineDesc& desc) {
    return desc.hasDepth ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_UNKNOWN;
}

}

namespace d3d12_mc {

bool meshPipelineSupported(std::string* why) {
    auto reject = [why](const char* reason) {
        if (why != nullptr) *why = reason;
        return false;
    };

    DeviceContext& ctx = deviceContext();
    if (!ctx.device) return reject("device not initialized");

    if (ctx.caps.featureLevel < D3D_FEATURE_LEVEL_12_2)
        return reject("feature level below 12_2 (project support policy; mesh API starts at SM 6.5)");
    if (!ctx.caps.meshShadersSupported())
        return reject("D3D12 mesh shader tier is 0 (not supported by this adapter)");
    if (!ctx.caps.dxcAvailable) return reject("dxcompiler.dll not available");

    ComPtr<ID3D12Device2> device2;
    if (FAILED(ctx.device.As(&device2)) || !device2)
        return reject("ID3D12Device2 is not available (CreatePipelineState required)");

    if (why != nullptr) why->clear();
    return true;
}

struct MeshRootSigInfo {
    std::vector<PipelineDesc::Binding> bindings;
    UINT segmentParam = 0;
    UINT geometryParam = 0;
    MeshRootLayout layout = MeshRootLayout::Standard;
    UINT constantBytes = 0;
    UINT constantParam = UINT_MAX;
    bool registered = false;
};

std::mutex gMeshRootSigMutex;
std::unordered_map<uint64_t, MeshRootSigInfo> gMeshRootSigs;

void recordMeshRootSig(uint64_t handle, const std::vector<PipelineDesc::Binding>& bindings,
                       UINT segmentParam, UINT geometryParam, MeshRootLayout layout,
                       UINT constantBytes, UINT constantParam) {
    std::lock_guard<std::mutex> lock(gMeshRootSigMutex);
    auto& info = gMeshRootSigs[handle];
    info = MeshRootSigInfo{bindings, segmentParam, geometryParam, layout, constantBytes,
                           constantParam};
    info.registered = true;
}

MeshRootSigInfo lookupMeshRootSig(uint64_t handle) {
    std::lock_guard<std::mutex> lock(gMeshRootSigMutex);
    const auto it = gMeshRootSigs.find(handle);
    return it == gMeshRootSigs.end() ? MeshRootSigInfo{} : it->second;
}

void forgetMeshRootSig(uint64_t handle) {
    std::lock_guard<std::mutex> lock(gMeshRootSigMutex);
    gMeshRootSigs.erase(handle);
}

namespace {
mcdr::Result<void*> createMeshPipelineImpl(const MeshPipelineDesc& desc, uint64_t externalRootSignature) {
    if (const auto r = ensureDevice(); !r)
        return mcdr::err("createMeshPipeline", r.error().message);
    std::string reason;
    if (!meshPipelineSupported(&reason)) return mcdr::err("createMeshPipeline", reason);

    if (desc.msDxil.empty()) {
        return mcdr::err("createMeshPipeline", "msDxil is empty (mesh shader bytecode is required)");
    }
    if (desc.colorCount < 0 || desc.colorCount > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT ||
        desc.colorTargets.size() != static_cast<size_t>(desc.colorCount)) {
        return mcdr::err("createMeshPipeline", "color target count does not match its descriptors");
    }
    if (desc.rasterMotion && (!desc.hasDepth || desc.psDxil.empty() || desc.colorCount < 2 ||
                              toDxgiFormat(desc.colorTargets.back().format) != DXGI_FORMAT_R32G32B32A32_FLOAT
                              ||
                              desc.colorTargets.back().writeMask != D3D12_COLOR_WRITE_ENABLE_ALL)) {
        return mcdr::err("createMeshPipeline",
                         "raster motion requires depth, a pixel shader and a final full RGBA32_FLOAT raw target");
    }

    ComPtr<ID3D12Device2> device2;
    HRESULT hr = deviceContext().device.As(&device2);
    if (FAILED(hr) || !device2) {
        return mcdr::err("createMeshPipeline", "ID3D12Device2 unavailable hr=" + hrHex(hr));
    }

    std::vector<uint8_t> cbvRegs;
    std::vector<D3D12_DESCRIPTOR_RANGE> srvRanges;
    std::vector<D3D12_STATIC_SAMPLER_DESC> staticSamplers;
    cbvRegs.reserve(desc.bindings.size());
    srvRanges.reserve(desc.bindings.size());
    staticSamplers.reserve(desc.bindings.size());
    for (const PipelineDesc::Binding& b : desc.bindings) {
        if (b.type == 0) {
            cbvRegs.push_back(b.reg);
            continue;
        }
        D3D12_DESCRIPTOR_RANGE r{};
        r.NumDescriptors = 1;
        r.RegisterSpace = 0;
        r.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
        r.BaseShaderRegister = b.reg;
        r.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRanges.push_back(r);
        if (b.type == 1) staticSamplers.push_back(makeStaticSampler(b.reg));
    }

    std::vector<D3D12_ROOT_PARAMETER> params;
    params.reserve(cbvRegs.size() + 1);
    for (uint8_t reg : cbvRegs) {
        D3D12_ROOT_PARAMETER p{};
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        p.Descriptor.ShaderRegister = reg;
        p.Descriptor.RegisterSpace = 0;
        p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params.push_back(p);
    }
    if (!srvRanges.empty()) {
        D3D12_ROOT_DESCRIPTOR_TABLE table{};
        table.NumDescriptorRanges = static_cast<UINT>(srvRanges.size());
        table.pDescriptorRanges = srvRanges.data();
        D3D12_ROOT_PARAMETER p{};
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p.DescriptorTable = table;
        p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params.push_back(p);
    }

    D3D12_ROOT_SIGNATURE_DESC rsDesc{};
    rsDesc.NumParameters = static_cast<UINT>(params.size());
    rsDesc.pParameters = params.empty() ? nullptr : params.data();
    rsDesc.NumStaticSamplers = static_cast<UINT>(staticSamplers.size());
    rsDesc.pStaticSamplers = staticSamplers.empty() ? nullptr : staticSamplers.data();
    rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    ComPtr<ID3D12RootSignature> rootSig;
    UINT meshSegmentParam = 0;
    UINT meshGeometryParam = 0;
    bool meshVisibleWork = false;
    ComPtr<ID3D12CommandSignature> terrainLayerSignature;
    UINT meshConstantParam = static_cast<UINT>(params.size());
    if (desc.pushConstantBytes > 128 || desc.pushConstantBytes % 4 != 0 ||
        cbvRegs.size() * 2 + (srvRanges.empty() ? 0 : 1) + desc.pushConstantBytes / 4 > 64) {
        return mcdr::err("createMeshPipeline", "root constant size or root DWORD budget exceeded");
    }
    if (externalRootSignature != 0) {
        const MeshRootSigInfo info = lookupMeshRootSig(externalRootSignature);
        if (!info.registered)
            return mcdr::err("createMeshPipeline", "External root signature metadata is unavailable");
        if (info.constantBytes != desc.pushConstantBytes)
            return mcdr::err("createMeshPipeline", "External root layout does not match pipeline");
        if (info.bindings.size() != desc.bindings.size() || !std::equal(
                info.bindings.begin(), info.bindings.end(),
                desc.bindings.begin(), [](const PipelineDesc::Binding& expected,
                                          const PipelineDesc::Binding& actual) {
                    return expected.type == actual.type && expected.reg == actual.reg;
                }))
            return mcdr::err("createMeshPipeline", "External root binding type/register layout differs");
        auto external = reinterpret_cast<ID3D12RootSignature*>(
            externalRootSignature);
        external->AddRef();
        rootSig.Attach(external);
        meshConstantParam = info.constantParam;
        meshSegmentParam = info.segmentParam;
        meshGeometryParam = info.geometryParam;
        meshVisibleWork = info.layout == MeshRootLayout::VisiblePage || info.layout == MeshRootLayout::VisibleLayer;
        if (info.layout == MeshRootLayout::VisibleLayer) {
            D3D12_INDIRECT_ARGUMENT_DESC args[2]{};
            args[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
            args[0].Constant.RootParameterIndex = info.geometryParam + 1u;
            args[0].Constant.Num32BitValuesToSet = 2;
            args[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;
            const D3D12_COMMAND_SIGNATURE_DESC signature{terrainLayerCommandBytes, 2, args, 0};
            const auto created = mcdr::checkHr(deviceContext().device->CreateCommandSignature(
                &signature, rootSig.Get(), IID_PPV_ARGS(&terrainLayerSignature)), "Create terrain layer signature");
            if (!created) return std::unexpected(created.error());
        }
        dbgLogInfo("createMeshPipeline: rs=0x%llx segParam=%u geoParam=%u as=%d\n",
                   static_cast<unsigned long long>(externalRootSignature), info.segmentParam,
                   info.geometryParam, desc.asDxil.empty() ? 0 : 1);
    } else {
        if (desc.pushConstantBytes != 0) {
            D3D12_ROOT_PARAMETER parameter{};
            parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            parameter.Constants = {0, 1, desc.pushConstantBytes / 4};
            parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            params.push_back(parameter);
            rsDesc.NumParameters = static_cast<UINT>(params.size());
            rsDesc.pParameters = params.data();
        }
        ComPtr<ID3DBlob> rsBlob, rsErr;
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC versioned{};
        versioned.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
        versioned.Desc_1_0 = rsDesc;
        hr = D3D12SerializeVersionedRootSignature(&versioned, &rsBlob, &rsErr);
        if (FAILED(hr)) {
            std::string msg = "D3D12SerializeVersionedRootSignature hr=" + hrHex(hr);
            if (rsErr && rsErr->GetBufferSize() > 0) {
                msg += " ";
                msg.append(static_cast<const char*>(rsErr->GetBufferPointer()), rsErr->GetBufferSize());
            }
            return mcdr::err("createMeshPipeline", std::move(msg));
        }
        hr = deviceContext().device->CreateRootSignature(0, rsBlob->GetBufferPointer(),
                                                         rsBlob->GetBufferSize(),
                                                         IID_PPV_ARGS(&rootSig));
        if (FAILED(hr)) {
            return mcdr::err("createMeshPipeline", "CreateRootSignature hr=" + hrHex(hr));
        }
    }

    D3D12_BLEND_DESC blend{};
    blend.AlphaToCoverageEnable = FALSE;
    blend.IndependentBlendEnable = TRUE;
    for (D3D12_RENDER_TARGET_BLEND_DESC& slot : blend.RenderTarget) {
        slot.BlendEnable = FALSE;
        slot.LogicOpEnable = FALSE;
        slot.SrcBlend = D3D12_BLEND_ONE;
        slot.DestBlend = D3D12_BLEND_ZERO;
        slot.BlendOp = D3D12_BLEND_OP_ADD;
        slot.SrcBlendAlpha = D3D12_BLEND_ONE;
        slot.DestBlendAlpha = D3D12_BLEND_ZERO;
        slot.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        slot.LogicOp = D3D12_LOGIC_OP_NOOP;
        slot.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }
    int numRT = 0;
    for (int i = 0; i < desc.colorCount; ++i) {
        const PipelineDesc::ColorTarget& ct = desc.colorTargets[static_cast<size_t>(i)];
        if (ct.format < 0) continue;
        numRT = i + 1;
        D3D12_RENDER_TARGET_BLEND_DESC& rt = blend.RenderTarget[i];
        rt.BlendEnable = ct.blendEnabled;
        rt.LogicOpEnable = FALSE;
        rt.SrcBlend = ct.blendEnabled ? meshBlendFactor(ct.srcColor) : D3D12_BLEND_ONE;
        rt.DestBlend = ct.blendEnabled ? meshBlendFactor(ct.dstColor) : D3D12_BLEND_ZERO;
        rt.BlendOp = meshBlendOp(ct.colorOp);
        rt.SrcBlendAlpha = ct.blendEnabled ? meshBlendFactor(ct.srcAlpha) : D3D12_BLEND_ONE;
        rt.DestBlendAlpha = ct.blendEnabled ? meshBlendFactor(ct.dstAlpha) : D3D12_BLEND_ZERO;
        rt.BlendOpAlpha = meshBlendOp(ct.alphaOp);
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

    D3D12_DEPTH_STENCIL_DESC ds{};
    ds.DepthEnable = desc.hasDepth ? TRUE : FALSE;
    ds.DepthWriteMask = desc.depthWrite ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    ds.DepthFunc = desc.hasDepth ? toCompare(desc.depthCompareOp) : D3D12_COMPARISON_FUNC_ALWAYS;
    ds.StencilEnable = FALSE;
    ds.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
    ds.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;

    D3D12_SHADER_BYTECODE ms{};
    ms.pShaderBytecode = desc.msDxil.data();
    ms.BytecodeLength = desc.msDxil.size();
    D3D12_SHADER_BYTECODE as{};
    if (!desc.asDxil.empty()) {
        as.pShaderBytecode = desc.asDxil.data();
        as.BytecodeLength = desc.asDxil.size();
    }
    D3D12_SHADER_BYTECODE ps{};
    if (!desc.psDxil.empty()) {
        ps.pShaderBytecode = desc.psDxil.data();
        ps.BytecodeLength = desc.psDxil.size();
    }

    StreamRenderTargets rtFormats{};
    for (int i = 0; i < desc.colorCount; ++i) {
        const PipelineDesc::ColorTarget& ct = desc.colorTargets[static_cast<size_t>(i)];
        rtFormats.RTFormats[i] = ct.format < 0 ? DXGI_FORMAT_UNKNOWN : toDxgiFormat(ct.format);
    }
    rtFormats.NumRenderTargets = static_cast<UINT>(numRT);

    using StreamRootSig = Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature*>;
    using StreamMs = Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, D3D12_SHADER_BYTECODE>;
    using StreamAs = Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS, D3D12_SHADER_BYTECODE>;
    using StreamPs = Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE>;
    using StreamBlend = Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, D3D12_BLEND_DESC>;
    using StreamRaster = Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC>;
    using StreamDepth = Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, D3D12_DEPTH_STENCIL_DESC>
        ;
    using StreamRtv = Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS,
                                StreamRenderTargets>;
    using StreamDsv = Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, DXGI_FORMAT>;
    using StreamSampleDesc = Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, DXGI_SAMPLE_DESC>;
    using StreamSampleMask = Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, UINT>;
    using StreamNodeMask = Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK, UINT>;

    StreamRootSig sRoot;
    sRoot.payload = rootSig.Get();
    StreamMs sMs;
    sMs.payload = ms;
    StreamAs sAs;
    sAs.payload = as;
    StreamPs sPs;
    sPs.payload = ps;
    StreamBlend sBlend;
    sBlend.payload = blend;
    StreamRaster sRaster;
    sRaster.payload = rs;
    StreamDepth sDepth;
    sDepth.payload = ds;
    StreamRtv sRtv;
    sRtv.payload = rtFormats;
    StreamDsv sDsv;
    sDsv.payload = depthStencilFormat(desc);
    StreamSampleDesc sSample;
    sSample.payload = DXGI_SAMPLE_DESC{1, 0};
    StreamSampleMask sMask;
    sMask.payload = UINT_MAX;
    StreamNodeMask sNode;
    sNode.payload = 0;

    auto pipeline = std::make_unique<Dx12Pipeline>();
    pipeline->shaderGeneration = allocateGraphicsPipelineGeneration();
    if (!pipeline->shaderGeneration)
        return mcdr::err("createMeshPipeline", "Graphics shader generation exhausted");
    pipeline->rootSignature = rootSig;
    pipeline->graphicsBindingLayoutKnown = true;
    for (const auto& binding : desc.bindings) {
        pipeline->graphicsBindingTypes.push_back(binding.type);
        pipeline->graphicsBindingRegisters.push_back(binding.reg);
    }
    pipeline->pushConstantBytes = desc.pushConstantBytes;
    pipeline->pushConstantParam = desc.pushConstantBytes ? meshConstantParam : UINT_MAX;
    pipeline->isMesh = true;
    pipeline->rasterMotion = desc.rasterMotion;
    pipeline->depthWriteCanRemoveOcclusion = depthWriteCanRemoveOcclusion(
        desc.hasDepth ? ds.DepthWriteMask : D3D12_DEPTH_WRITE_MASK_ZERO, ds.DepthFunc);
    pipeline->rasterMotionWritesWorldColor = false;
    const int worldColorCount = desc.colorCount - (desc.rasterMotion ? 1 : 0);
    pipeline->colorTargetFormats.reserve(static_cast<size_t>(numRT));
    for (int targetIndex = 0; targetIndex < worldColorCount; ++targetIndex) {
        const auto& target = desc.colorTargets[static_cast<size_t>(targetIndex)];
        if (target.format >= 0 && target.writeMask != 0) pipeline->rasterMotionWritesWorldColor = true;
    }
    pipeline->colorTargetCount = static_cast<UINT>(numRT);
    for (int targetIndex = 0; targetIndex < numRT; ++targetIndex) {
        pipeline->colorTargetFormats.push_back(toDxgiFormat(
            desc.colorTargets[static_cast<size_t>(targetIndex)].format));
    }
    pipeline->depthTargetFormat = desc.hasDepth ? toDxgiFormat(desc.depthFormat) : DXGI_FORMAT_UNKNOWN;
    pipeline->segmentParam = meshSegmentParam;
    pipeline->geometryParam = meshGeometryParam;
    pipeline->meshVisibleWork = meshVisibleWork;
    pipeline->terrainLayerSignature = std::move(terrainLayerSignature);

    auto buildPso = [&](bool withAs, bool withPs, ComPtr<ID3D12PipelineState>& out) -> mcdr::Result<void> {
        std::vector<unsigned char> stream;
        stream.reserve(512);
        appendSubobjects(stream, sRoot, sMs);
        if (withAs) appendSubobjects(stream, sAs);
        if (withPs) appendSubobjects(stream, sPs);
        appendSubobjects(stream, sBlend, sRaster, sDepth, sRtv, sDsv, sSample, sMask);

        D3D12_PIPELINE_STATE_STREAM_DESC sd{};
        sd.SizeInBytes = stream.size();
        sd.pPipelineStateSubobjectStream = stream.data();

        dbgLogInfo("createMeshPipeline: stream=%zuB as=%d ps=%d rt=%d dsv=%d cull=%d wire=%d\n",
                   static_cast<size_t>(sd.SizeInBytes), withAs ? 1 : 0, withPs ? 1 : 0, numRT,
                   static_cast<int>(sDsv.payload), desc.cullEnabled ? 1 : 0, desc.polygonMode == 1 ? 1 : 0);
        const HRESULT h = device2->CreatePipelineState(&sd, IID_PPV_ARGS(&out));
        if (FAILED(h)) {
            ComPtr<ID3D12InfoQueue> iq;
            if (SUCCEEDED(device2->QueryInterface(IID_PPV_ARGS(&iq))) && iq) {
                const UINT64 stored = iq->GetNumStoredMessages();
                dbgLogWarn("PSO infoqueue: %llu stored message(s)", static_cast<unsigned long long>(stored));
                for (UINT64 k = 0; k < stored && k < 8; ++k) {
                    SIZE_T len = 0;
                    if (FAILED(iq->GetMessage(k, nullptr, &len)) || len == 0) continue;
                    std::vector<char> buf(len);
                    auto* msg = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
                    if (SUCCEEDED(iq->GetMessage(k, msg, &len))) {
                        dbgLogWarn("PSO infoqueue[%d]: %s", static_cast<int>(msg->Severity),
                                   msg->pDescription ? msg->pDescription : "");
                    }
                }
            }
            return mcdr::err("createMeshPipeline", "CreatePipelineState hr=" + hrHex(h));
        }
        return {};
    };

    if (auto r = buildPso(!desc.asDxil.empty(), !desc.psDxil.empty(), pipeline->withDepth); !r)
        return std::unexpected(r.error());
    if (!desc.hasDepth) {
        const DXGI_FORMAT saved = sDsv.payload;
        sDsv.payload = DXGI_FORMAT_UNKNOWN;
        ds.DepthEnable = FALSE;
        ds.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        ds.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        sDepth.payload = ds;
        auto r = buildPso(!desc.asDxil.empty(), !desc.psDxil.empty(), pipeline->withoutDepth);
        sDsv.payload = saved;
        if (!r) return std::unexpected(r.error());
    }

    return pipeline.release();
}

}

mcdr::Result<void> dispatchMesh(void* ctxHandle, int x, int y, int z) {
    auto* ctx = static_cast<CommandContext*>(ctxHandle);
    if (ctx == nullptr) {
        return mcdr::err("dispatchMesh", "command context is null");
    }
    if (ctx->commandList == nullptr || !ctx->listOpen) {
        return mcdr::err("dispatchMesh", "command list is not open");
    }
    if (!ctx->inRenderPass) return mcdr::err("dispatchMesh", "render pass is not open");
    if (!ctx->currentPipeline || !ctx->currentPipeline->isMesh)
        return mcdr::err("dispatchMesh", "mesh pipeline is not bound");
    if (x <= 0 || y <= 0 || z <= 0 || x > 65535 || y > 65535 || z > 65535
        || static_cast<uint64_t>(x) * y * z > (1ull << 22))
        return mcdr::err("dispatchMesh", "invalid group counts (axis <=65535, product <=4194304)");

    if (const auto ready = ensureGraphicsState(ctx); !ready) return std::unexpected(ready.error());
    ComPtr<ID3D12GraphicsCommandList6> list6;
    HRESULT hr = ctx->commandList->QueryInterface(IID_PPV_ARGS(&list6));
    if (FAILED(hr) || !list6) {
        return mcdr::err("dispatchMesh", "ID3D12GraphicsCommandList6 unavailable hr=" + hrHex(hr));
    }

    d3d12_mc::frame_calls::record(d3d12_mc::FrameCall::Dispatches);
    list6->DispatchMesh(static_cast<UINT>(x), static_cast<UINT>(y), static_cast<UINT>(z));
    recordDepthAttachmentDraw(ctx);
    ctx->colorTargetsWritten = true;
    for (size_t i = 0; i < ctx->activeColorTargetsTouched.size(); ++i)
        ctx->activeColorTargetsTouched[i] = true;
    return {};
}

}

namespace d3d12_mc {

mcdr::Result<uint64_t> createMeshRootSignature(const std::vector<PipelineDesc::Binding>& bindings,
                                               MeshRootLayout layout, uint32_t pushConstantBytes) {
    if (const auto r = ensureDevice(); !r)
        return mcdr::err("createMeshRootSignature", r.error().message);

    const bool meshExtras = layout != MeshRootLayout::Standard;
    const bool visibleWork = layout == MeshRootLayout::VisiblePage;
    const bool visibleLayer = layout == MeshRootLayout::VisibleLayer;
    std::vector<uint8_t> cbvRegs;
    std::vector<D3D12_DESCRIPTOR_RANGE> srvRanges;
    std::vector<D3D12_STATIC_SAMPLER_DESC> staticSamplers;
    for (const PipelineDesc::Binding& b : bindings) {
        if (b.type == 0) {
            cbvRegs.push_back(b.reg);
            continue;
        }
        D3D12_DESCRIPTOR_RANGE r{};
        r.NumDescriptors = 1;
        r.RegisterSpace = 0;
        r.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
        r.BaseShaderRegister = b.reg;
        r.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRanges.push_back(r);
        if (b.type == 1) staticSamplers.push_back(makeStaticSampler(b.reg));
    }

    D3D12_ROOT_PARAMETER segmentCbv{};
    segmentCbv.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    segmentCbv.Descriptor.ShaderRegister = 8;
    segmentCbv.Descriptor.RegisterSpace = 0;
    segmentCbv.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_DESCRIPTOR_RANGE vbRange{};
    vbRange.NumDescriptors = 1;
    vbRange.RegisterSpace = 0;
    vbRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    vbRange.BaseShaderRegister = 14;
    vbRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    D3D12_DESCRIPTOR_RANGE ibRange = vbRange;
    ibRange.BaseShaderRegister = 15;
    D3D12_DESCRIPTOR_RANGE sectionRange = vbRange;
    sectionRange.BaseShaderRegister = 16;
    const D3D12_DESCRIPTOR_RANGE geometryRanges[3] = {vbRange, ibRange, sectionRange};

    std::vector<D3D12_ROOT_PARAMETER> params;
    params.reserve(cbvRegs.size() + 3);
    for (uint8_t reg : cbvRegs) {
        D3D12_ROOT_PARAMETER p{};
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        p.Descriptor.ShaderRegister = reg;
        p.Descriptor.RegisterSpace = 0;
        p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params.push_back(p);
    }
    if (!srvRanges.empty()) {
        D3D12_ROOT_PARAMETER p{};
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p.DescriptorTable.NumDescriptorRanges = static_cast<UINT>(srvRanges.size());
        p.DescriptorTable.pDescriptorRanges = srvRanges.data();
        p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params.push_back(p);
    }
    if (meshExtras) {
        params.push_back(segmentCbv);
        if (visibleWork || visibleLayer) {
            const UINT first = visibleLayer ? terrainPageMetadataRegister : 14u;
            const UINT last = visibleLayer ? terrainPageMetadataRegister : 16u;
            for (UINT shaderRegister = first; shaderRegister <= last; ++shaderRegister) {
                D3D12_ROOT_PARAMETER parameter{};
                parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
                parameter.Descriptor.ShaderRegister = shaderRegister;
                parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                params.push_back(parameter);
            }
            D3D12_ROOT_PARAMETER base{};
            base.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            base.Constants.ShaderRegister = 9;
            base.Constants.Num32BitValues = visibleLayer ? 2u : 1u;
            base.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            params.push_back(base);
        } else {
            D3D12_ROOT_PARAMETER parameter{};
            parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            parameter.DescriptorTable.NumDescriptorRanges = 3u;
            parameter.DescriptorTable.pDescriptorRanges = geometryRanges;
            parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            params.push_back(parameter);
        }
    }

    const UINT segmentParam = static_cast<UINT>(cbvRegs.size()) + (srvRanges.empty() ? 0u : 1u);
    const UINT geometryParam = segmentParam + 1u;
    const UINT constantParam = static_cast<UINT>(params.size());
    const size_t rootDwords = cbvRegs.size() * 2 + (srvRanges.empty() ? 0 : 1) +
                              (meshExtras ? (visibleLayer ? 6 : visibleWork ? 9 : 3) : 0) + pushConstantBytes / 4;
    if (pushConstantBytes > 128 || pushConstantBytes % 4 != 0 || rootDwords > 64) {
        return mcdr::err("createMeshRootSignature", "root constant size or root DWORD budget exceeded");
    }
    if (pushConstantBytes != 0) {
        D3D12_ROOT_PARAMETER parameter{};
        parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        parameter.Constants = {0, 1, pushConstantBytes / 4};
        parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params.push_back(parameter);
    }

    D3D12_ROOT_SIGNATURE_DESC rsDesc{};
    rsDesc.NumParameters = static_cast<UINT>(params.size());
    rsDesc.pParameters = params.empty() ? nullptr : params.data();
    rsDesc.NumStaticSamplers = static_cast<UINT>(staticSamplers.size());
    rsDesc.pStaticSamplers = staticSamplers.empty() ? nullptr : staticSamplers.data();
    rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
    if (visibleLayer) rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
    if (!meshExtras) {
        rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    }

    ComPtr<ID3DBlob> rsBlob, rsErr;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC versioned{};
    versioned.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
    versioned.Desc_1_0 = rsDesc;
    HRESULT hr = D3D12SerializeVersionedRootSignature(&versioned, &rsBlob, &rsErr);
    if (FAILED(hr)) {
        std::string msg = "D3D12SerializeVersionedRootSignature hr=" + hrHex(hr);
        if (rsErr && rsErr->GetBufferSize() > 0) {
            msg += " ";
            msg.append(static_cast<const char*>(rsErr->GetBufferPointer()), rsErr->GetBufferSize());
        }
        return mcdr::err("createMeshRootSignature", std::move(msg));
    }
    ComPtr<ID3D12RootSignature> rootSig;
    hr = deviceContext().device->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
                                                     IID_PPV_ARGS(&rootSig));
    if (FAILED(hr)) {
        return mcdr::err("createMeshRootSignature", "CreateRootSignature hr=" + hrHex(hr));
    }
    ID3D12RootSignature* raw = rootSig.Detach();
    const uint64_t handle = reinterpret_cast<uintptr_t>(raw);
    recordMeshRootSig(handle, bindings, meshExtras ? segmentParam : 0, meshExtras ? geometryParam : 0,
                      layout, pushConstantBytes, pushConstantBytes ? constantParam : UINT_MAX);
    return handle;
}

void releaseMeshRootSignature(uint64_t rootSignature) {
    if (rootSignature == 0) return;
    forgetMeshRootSig(rootSignature);
    auto* sig = reinterpret_cast<ID3D12RootSignature*>(rootSignature);
    sig->Release();
}

mcdr::Result<void*> createMeshPipeline(const MeshPipelineDesc& desc) {
    return createMeshPipelineImpl(desc, 0);
}

mcdr::Result<void*> createMeshPipeline(const MeshPipelineDesc& desc, uint64_t externalRootSignature) {
    return createMeshPipelineImpl(desc, externalRootSignature);
}

}
