module;

#include "_d3d12_module_prelude.h"
#include "d3d12_frame_calls.h"
#include "mcdr_smaa_luts.h"
#include <cwchar>
#include <initializer_list>

module mcdr.d3d12.device;

import mcdr.error;

namespace d3d12_mc {
namespace {

}

mcdr::Result<void> initBlitPipeline() {
    if (auto d = ensureDevice(); !d) return mcdr::err("initBlitPipeline", errorMessage(d.error()));
    if (deviceContext().blitPipeline) return {};

    auto bp = std::make_unique<BlitPipeline>();

    ComPtr<ID3D12RootSignature> rootSig;
    {
        D3D12_DESCRIPTOR_RANGE srvRange{};
        srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRange.NumDescriptors = 1;
        srvRange.BaseShaderRegister = 0;
        srvRange.RegisterSpace = 0;
        srvRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_DESCRIPTOR_RANGE ranges[] = {srvRange};

        D3D12_ROOT_DESCRIPTOR_TABLE table{};
        table.NumDescriptorRanges = 1;
        table.pDescriptorRanges = ranges;

        D3D12_ROOT_PARAMETER param{};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        param.DescriptorTable = table;
        param.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_ROOT_PARAMETER hdrParam{};
        hdrParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        hdrParam.Constants.ShaderRegister = 0;
        hdrParam.Constants.RegisterSpace = 0;
        hdrParam.Constants.Num32BitValues = 4;
        hdrParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_ROOT_PARAMETER params[2] = {param, hdrParam};

        D3D12_STATIC_SAMPLER_DESC staticSam{};
        staticSam.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        staticSam.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        staticSam.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        staticSam.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        staticSam.MipLODBias = 0.0f;
        staticSam.MaxAnisotropy = 1;
        staticSam.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        staticSam.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
        staticSam.MinLOD = 0.0f;
        staticSam.MaxLOD = D3D12_FLOAT32_MAX;
        staticSam.ShaderRegister = 0;
        staticSam.RegisterSpace = 0;
        staticSam.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_ROOT_SIGNATURE_DESC rsDesc{};
        rsDesc.NumParameters = 2;
        rsDesc.pParameters = params;
        rsDesc.NumStaticSamplers = 1;
        rsDesc.pStaticSamplers = &staticSam;
        rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

        ComPtr<ID3DBlob> rsBlob, rsErr;
        HRESULT hr = D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1_0, &rsBlob, &rsErr);
        if (FAILED(hr)) {
            return mcdr::err("initBlitPipeline",
                             "initBlitPipeline: SerializeRootSignature hr=0x" + formatBackendResult(hr));
        }
        hr = deviceContext().device->CreateRootSignature(0, rsBlob->GetBufferPointer(),
                                                         rsBlob->GetBufferSize(),
                                                         IID_PPV_ARGS(&rootSig));
        if (FAILED(hr)) {
            return mcdr::err("initBlitPipeline",
                             "initBlitPipeline: CreateRootSignature hr=0x" + formatBackendResult(hr));
        }
    }

    const std::string smProfile = graphicsShaderModelProfile();
    if (smProfile.empty()) {
        return mcdr::err("initBlitPipeline", "initBlitPipeline: " + sm69RequirementText());
    }
    std::vector<uint8_t> vsDxil, psDxil;

    auto vsDxc = compileHlslResource(L"BLIT_VS", "main", "vs_" + smProfile, vsDxil);
    if (!vsDxc) {
        return mcdr::err("initBlitPipeline", "blit_vs (DXC): " + firstLine(vsDxc.error().message));
    }
    auto psDxc = compileHlslResource(L"BLIT_PS", "main", "ps_" + smProfile, psDxil);
    if (!psDxc) {
        return mcdr::err("initBlitPipeline", "blit_ps (DXC): " + firstLine(psDxc.error().message));
    }
    const void* vsCode = vsDxil.data();
    SIZE_T vsCodeSize = vsDxil.size();
    const void* psCode = psDxil.data();
    SIZE_T psCodeSize = psDxil.size();
    dbgLogInfo("initBlitPipeline: blit pipeline compiled with DXC SM %s (DXIL vs=%zuB ps=%zuB)",
               smProfile.c_str(),
               vsDxil.size(), psDxil.size());

    std::vector<uint8_t> hdrPsDxil;

    auto hdrDxc = compileHlslResource(L"BLIT_HDR_PS", "main", "ps_" + smProfile, hdrPsDxil);
    if (!hdrDxc) {
        return mcdr::err("initBlitPipeline", "blit HDR PS (DXC): " + firstLine(hdrDxc.error().message));
    }
    const void* hdrPsCode = hdrPsDxil.data();
    SIZE_T hdrPsCodeSize = hdrPsDxil.size();

    auto createBlitPso = [&](const void* pixCode, SIZE_T pixSize, DXGI_FORMAT rtvFormat,
                             ComPtr<ID3D12PipelineState>& outPso) -> mcdr::Result<void> {
        D3D12_INPUT_ELEMENT_DESC ie[2] = {};
        ie[0].SemanticName = "POSITION";
        ie[0].SemanticIndex = 0;
        ie[0].Format = DXGI_FORMAT_R32G32_FLOAT;
        ie[0].InputSlot = 0;
        ie[0].AlignedByteOffset = 0;
        ie[0].InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
        ie[0].InstanceDataStepRate = 0;

        ie[1].SemanticName = "TEXCOORD";
        ie[1].SemanticIndex = 0;
        ie[1].Format = DXGI_FORMAT_R32G32_FLOAT;
        ie[1].InputSlot = 0;
        ie[1].AlignedByteOffset = 8;
        ie[1].InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
        ie[1].InstanceDataStepRate = 0;

        D3D12_RENDER_TARGET_BLEND_DESC rtBlend{};
        rtBlend.BlendEnable = FALSE;
        rtBlend.LogicOpEnable = FALSE;
        rtBlend.SrcBlend = D3D12_BLEND_ONE;
        rtBlend.DestBlend = D3D12_BLEND_ZERO;
        rtBlend.BlendOp = D3D12_BLEND_OP_ADD;
        rtBlend.SrcBlendAlpha = D3D12_BLEND_ONE;
        rtBlend.DestBlendAlpha = D3D12_BLEND_ZERO;
        rtBlend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        rtBlend.LogicOp = D3D12_LOGIC_OP_NOOP;
        rtBlend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

        D3D12_BLEND_DESC blendDesc{};
        blendDesc.AlphaToCoverageEnable = FALSE;
        blendDesc.IndependentBlendEnable = FALSE;
        blendDesc.RenderTarget[0] = rtBlend;

        D3D12_RASTERIZER_DESC rasterDesc{};
        rasterDesc.FillMode = D3D12_FILL_MODE_SOLID;
        rasterDesc.CullMode = D3D12_CULL_MODE_NONE;
        rasterDesc.FrontCounterClockwise = FALSE;
        rasterDesc.DepthBias = D3D12_DEFAULT_DEPTH_BIAS;
        rasterDesc.DepthBiasClamp = D3D12_DEFAULT_DEPTH_BIAS_CLAMP;
        rasterDesc.SlopeScaledDepthBias = D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS;
        rasterDesc.DepthClipEnable = TRUE;
        rasterDesc.MultisampleEnable = FALSE;
        rasterDesc.AntialiasedLineEnable = FALSE;

        D3D12_DEPTH_STENCIL_DESC dsDesc{};
        dsDesc.DepthEnable = FALSE;
        dsDesc.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        dsDesc.StencilEnable = FALSE;

        D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
        psoDesc.pRootSignature = rootSig.Get();
        psoDesc.VS = {vsCode, vsCodeSize};
        psoDesc.PS = {pixCode, pixSize};
        psoDesc.InputLayout = {ie, 2};
        psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        psoDesc.NumRenderTargets = 1;
        psoDesc.RTVFormats[0] = rtvFormat;
        psoDesc.DSVFormat = DXGI_FORMAT_UNKNOWN;
        psoDesc.SampleDesc.Count = 1;
        psoDesc.SampleMask = UINT_MAX;
        psoDesc.BlendState = blendDesc;
        psoDesc.RasterizerState = rasterDesc;
        psoDesc.DepthStencilState = dsDesc;
        psoDesc.Flags = static_cast<D3D12_PIPELINE_STATE_FLAGS>(0);

        recordPipelineCreation();
        const HRESULT hr = deviceContext().device->CreateGraphicsPipelineState(
            &psoDesc, IID_PPV_ARGS(&outPso));
        if (FAILED(hr)) {
            return mcdr::err("initBlitPipeline",
                             "initBlitPipeline: CreateGraphicsPipelineState(rtv=" +
                             std::to_string(rtvFormat) + ") hr=0x" + formatBackendResult(hr));
        }
        return {};
    };

    ComPtr<ID3D12PipelineState> pso;
    if (auto cr = createBlitPso(psCode, psCodeSize, DXGI_FORMAT_R8G8B8A8_UNORM, pso); !cr) {
        return cr;
    }
    ComPtr<ID3D12PipelineState> psoHdr;
    if (auto cr = createBlitPso(hdrPsCode, hdrPsCodeSize, DXGI_FORMAT_R16G16B16A16_FLOAT, psoHdr); !cr) {
        return cr;
    }

    {
        struct Vertex {
            float x, y;
            float u, v;
        };
        Vertex verts[4] = {
            {-1.0f, -1.0f, 0.0f, 1.0f},
            {1.0f, -1.0f, 1.0f, 1.0f},
            {-1.0f, 1.0f, 0.0f, 0.0f},
            {1.0f, 1.0f, 1.0f, 0.0f},
        };
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        hp.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
        hp.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = sizeof(verts);
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        rd.Flags = D3D12_RESOURCE_FLAG_NONE;
        HRESULT hr = frame_calls::createCommittedResource(deviceContext().device, &hp, D3D12_HEAP_FLAG_NONE,
                                                          &rd,
                                                          D3D12_RESOURCE_STATE_GENERIC_READ,
                                                          nullptr,
                                                          IID_PPV_ARGS(&bp->vertBuf));
        if (FAILED(hr)) {
            return mcdr::err("initBlitPipeline",
                             "initBlitPipeline: vertBuf create hr=0x" + formatBackendResult(hr));
        }
        void* p = nullptr;
        hr = bp->vertBuf->Map(0, nullptr, &p);
        if (SUCCEEDED(hr) && p) {
            std::memcpy(p, verts, sizeof(verts));
            bp->vertBuf->Unmap(0, nullptr);
        }
        bp->vbView.BufferLocation = bp->vertBuf->GetGPUVirtualAddress();
        bp->vbView.SizeInBytes = sizeof(verts);
        bp->vbView.StrideInBytes = sizeof(Vertex);
    }

    {
        uint16_t idxs[6] = {0, 1, 2, 1, 3, 2};
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = sizeof(idxs);
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        rd.Flags = D3D12_RESOURCE_FLAG_NONE;
        HRESULT hr = frame_calls::createCommittedResource(deviceContext().device, &hp, D3D12_HEAP_FLAG_NONE,
                                                          &rd,
                                                          D3D12_RESOURCE_STATE_GENERIC_READ,
                                                          nullptr,
                                                          IID_PPV_ARGS(&bp->idxBuf));
        if (FAILED(hr)) {
            return mcdr::err("initBlitPipeline",
                             "initBlitPipeline: idxBuf create hr=0x" + formatBackendResult(hr));
        }
        void* p = nullptr;
        hr = bp->idxBuf->Map(0, nullptr, &p);
        if (SUCCEEDED(hr) && p) {
            std::memcpy(p, idxs, sizeof(idxs));
            bp->idxBuf->Unmap(0, nullptr);
        }
        bp->ibView.BufferLocation = bp->idxBuf->GetGPUVirtualAddress();
        bp->ibView.SizeInBytes = sizeof(idxs);
        bp->ibView.Format = DXGI_FORMAT_R16_UINT;
    }

    bp->rootSig = rootSig;
    bp->pso = pso;
    bp->psoHdr = psoHdr;
    deviceContext().blitPipeline = std::move(bp);
    dbgLogInfo("initBlitPipeline: done rootSig=%p pso=%p psoHdr=%p",
               reinterpret_cast<void*>(rootSig.Get()), reinterpret_cast<void*>(pso.Get()),
               reinterpret_cast<void*>(psoHdr.Get()));
    return {};
}

const BlitPipeline* getBlitPipeline() { return deviceContext().blitPipeline.get(); }

mcdr::Result<void> initSharpenPipeline() {
    if (auto d = ensureDevice(); !d) return mcdr::err("initSharpenPipeline", errorMessage(d.error()));
    if (deviceContext().sharpenPipeline) return {};

    if (auto b = initBlitPipeline(); !b) {
        return mcdr::err("initSharpenPipeline", errorMessage(b.error()));
    }
    const BlitPipeline* bp = getBlitPipeline();
    if (bp == nullptr) {
        return mcdr::err("initSharpenPipeline", "initSharpenPipeline: blit pipeline unavailable");
    }

    auto sp = std::make_unique<SharpenPipeline>();
    ComPtr<ID3D12RootSignature> rootSig;
    {
        D3D12_DESCRIPTOR_RANGE srvRange{};
        srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRange.NumDescriptors = 1;
        srvRange.BaseShaderRegister = 0;
        srvRange.RegisterSpace = 0;
        srvRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_ROOT_DESCRIPTOR_TABLE table{};
        table.NumDescriptorRanges = 1;
        table.pDescriptorRanges = &srvRange;

        D3D12_ROOT_PARAMETER params[2] = {};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[0].DescriptorTable = table;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[1].Constants.ShaderRegister = 1;
        params[1].Constants.RegisterSpace = 0;
        params[1].Constants.Num32BitValues = 4;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_STATIC_SAMPLER_DESC staticSam{};
        staticSam.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        staticSam.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        staticSam.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        staticSam.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        staticSam.MipLODBias = 0.0f;
        staticSam.MaxAnisotropy = 1;
        staticSam.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        staticSam.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
        staticSam.MinLOD = 0.0f;
        staticSam.MaxLOD = D3D12_FLOAT32_MAX;
        staticSam.ShaderRegister = 0;
        staticSam.RegisterSpace = 0;
        staticSam.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_ROOT_SIGNATURE_DESC rsDesc{};
        rsDesc.NumParameters = 2;
        rsDesc.pParameters = params;
        rsDesc.NumStaticSamplers = 1;
        rsDesc.pStaticSamplers = &staticSam;
        rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

        ComPtr<ID3DBlob> rsBlob, rsErr;
        HRESULT hr = D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1_0, &rsBlob, &rsErr);
        if (FAILED(hr)) {
            return mcdr::err("initSharpenPipeline",
                             "initSharpenPipeline: SerializeRootSignature hr=0x" + formatBackendResult(hr));
        }
        hr = deviceContext().device->CreateRootSignature(0, rsBlob->GetBufferPointer(),
                                                         rsBlob->GetBufferSize(),
                                                         IID_PPV_ARGS(&rootSig));
        if (FAILED(hr)) {
            return mcdr::err("initSharpenPipeline",
                             "initSharpenPipeline: CreateRootSignature hr=0x" + formatBackendResult(hr));
        }
    }

    const std::string smProfile = graphicsShaderModelProfile();
    if (smProfile.empty()) {
        return mcdr::err("initSharpenPipeline", "initSharpenPipeline: " + sm69RequirementText());
    }
    std::vector<uint8_t> vsDxil, psDxil;

    auto vsDxc = compileHlslResource(L"BLIT_VS", "main", "vs_" + smProfile, vsDxil);
    if (!vsDxc) {
        return mcdr::err("initSharpenPipeline", "sharpen_vs (DXC): " + firstLine(vsDxc.error().message));
    }
    auto psDxc = compileHlslResource(L"SHARPEN_PS", "main", "ps_" + smProfile, psDxil);
    if (!psDxc) {
        return mcdr::err("initSharpenPipeline", "sharpen_ps (DXC): " + firstLine(psDxc.error().message));
    }
    const void* vsCode = vsDxil.data();
    SIZE_T vsCodeSize = vsDxil.size();
    const void* psCode = psDxil.data();
    SIZE_T psCodeSize = psDxil.size();
    dbgLogInfo("initSharpenPipeline: compiled with DXC SM %s", smProfile.c_str());

    ComPtr<ID3D12PipelineState> pso;
    {
        D3D12_INPUT_ELEMENT_DESC ie[2] = {};
        ie[0].SemanticName = "POSITION";
        ie[0].Format = DXGI_FORMAT_R32G32_FLOAT;
        ie[0].InputSlot = 0;
        ie[0].AlignedByteOffset = 0;
        ie[0].InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
        ie[1].SemanticName = "TEXCOORD";
        ie[1].Format = DXGI_FORMAT_R32G32_FLOAT;
        ie[1].InputSlot = 0;
        ie[1].AlignedByteOffset = 8;
        ie[1].InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;

        D3D12_RENDER_TARGET_BLEND_DESC rtBlend{};
        rtBlend.BlendEnable = FALSE;
        rtBlend.SrcBlend = D3D12_BLEND_ONE;
        rtBlend.DestBlend = D3D12_BLEND_ZERO;
        rtBlend.BlendOp = D3D12_BLEND_OP_ADD;
        rtBlend.SrcBlendAlpha = D3D12_BLEND_ONE;
        rtBlend.DestBlendAlpha = D3D12_BLEND_ZERO;
        rtBlend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        rtBlend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

        D3D12_BLEND_DESC blendDesc{};
        blendDesc.RenderTarget[0] = rtBlend;

        D3D12_RASTERIZER_DESC rasterDesc{};
        rasterDesc.FillMode = D3D12_FILL_MODE_SOLID;
        rasterDesc.CullMode = D3D12_CULL_MODE_NONE;
        rasterDesc.DepthClipEnable = TRUE;

        D3D12_DEPTH_STENCIL_DESC dsDesc{};
        dsDesc.DepthEnable = FALSE;
        dsDesc.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        dsDesc.StencilEnable = FALSE;

        D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
        psoDesc.pRootSignature = rootSig.Get();
        psoDesc.VS = {vsCode, vsCodeSize};
        psoDesc.PS = {psCode, psCodeSize};
        psoDesc.InputLayout = {ie, 2};
        psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        psoDesc.NumRenderTargets = 1;
        psoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        psoDesc.DSVFormat = DXGI_FORMAT_UNKNOWN;
        psoDesc.SampleDesc.Count = 1;
        psoDesc.SampleMask = UINT_MAX;
        psoDesc.BlendState = blendDesc;
        psoDesc.RasterizerState = rasterDesc;
        psoDesc.DepthStencilState = dsDesc;

        recordPipelineCreation();
        HRESULT hr = deviceContext().device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&pso));
        if (FAILED(hr)) {
            return mcdr::err("initSharpenPipeline",
                             "initSharpenPipeline: CreateGraphicsPipelineState hr=0x" + formatBackendResult(
                                 hr));
        }
    }

    sp->rootSig = rootSig;
    sp->pso = pso;
    sp->vertBuf = bp->vertBuf;
    sp->idxBuf = bp->idxBuf;
    sp->vbView = bp->vbView;
    sp->ibView = bp->ibView;
    deviceContext().sharpenPipeline = std::move(sp);
    dbgLogInfo("initSharpenPipeline: done rootSig=%p pso=%p", reinterpret_cast<void*>(rootSig.Get()),
               reinterpret_cast<void*>(pso.Get()));
    return {};
}

const SharpenPipeline* getSharpenPipeline() { return deviceContext().sharpenPipeline.get(); }

namespace {

struct PostprocessTextureInput {
    ID3D12Resource* resource;
    DXGI_FORMAT format;
    UINT rootParameter;
};

mcdr::Result<void> bindPostprocessTextures(CommandContext* context, ID3D12GraphicsCommandList* commandList,
                                           std::initializer_list<PostprocessTextureInput> inputs) {
    for (const auto& input : inputs) {
        if (!input.resource)
            return
                mcdr::err("bindPostprocessTextures", "Postprocess texture is unavailable");
    }
    auto allocated = allocateDrawDescriptors(context, static_cast<UINT>(inputs.size()));
    if (!allocated) return std::unexpected(allocated.error());
    restoreDrawHeap(context);
    auto cpu = allocated->cpu;
    auto gpu = allocated->gpu;
    for (const auto& input : inputs) {
        D3D12_SHADER_RESOURCE_VIEW_DESC description{};
        description.Format = input.format;
        description.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        description.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        description.Texture2D.MipLevels = 1;
        deviceContext().device->CreateShaderResourceView(input.resource, &description, cpu);
        commandList->SetGraphicsRootDescriptorTable(input.rootParameter, gpu);
        cpu.ptr += deviceContext().drawInc;
        gpu.ptr += deviceContext().drawInc;
    }
    return {};
}

}

mcdr::Result<void> blitBindSourceTexture(CommandContext* ctx, Dx12Object* srcTex,
                                         ID3D12GraphicsCommandList* cmd) {
    if (!srcTex || !srcTex->resource) {
        return mcdr::err("blitBindSourceTexture", "blitBindSourceTexture: null or invalid srcTex");
    }
    transitionTextureTo(ctx, srcTex,
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                        | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

    DXGI_FORMAT viewFmt = srcTex->resource->GetDesc().Format;
    switch (viewFmt) {
        case DXGI_FORMAT_D32_FLOAT: viewFmt = DXGI_FORMAT_R32_FLOAT;
            break;
        case DXGI_FORMAT_D16_UNORM: viewFmt = DXGI_FORMAT_R16_UNORM;
            break;
        default: break;
    }
    return bindPostprocessTextures(ctx, cmd, {{srcTex->resource.Get(), viewFmt, 0}});
}

namespace {

bool gSmaaTargetsInSrvState = false;

mcdr::Result<void> smaaEnsureTargets(UINT64 w, UINT64 h) {
    if (deviceContext().smaaEdges && deviceContext().smaaWidth == w && deviceContext().smaaHeight == h) {
        return {};
    }
    if (!deviceContext().smaaRtvHeap) {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = 3;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        HRESULT hr = deviceContext().device->CreateDescriptorHeap(
            &hd, IID_PPV_ARGS(&deviceContext().smaaRtvHeap));
        if (FAILED(hr)) {
            return mcdr::err("smaaEnsureTargets",
                             "CreateDescriptorHeap(RTV 3) hr=0x" + formatBackendResult(hr));
        }
        deviceContext().smaaEdgesRtv = deviceContext().smaaRtvHeap->GetCPUDescriptorHandleForHeapStart();
        deviceContext().smaaWeightsRtv = deviceContext().smaaEdgesRtv;
        deviceContext().smaaWeightsRtv.ptr += deviceContext().rtvInc;
        deviceContext().smaaWorldResultRtv = deviceContext().smaaEdgesRtv;
        deviceContext().smaaWorldResultRtv.ptr += deviceContext().rtvInc * 2;
    }

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = w;
    desc.Height = static_cast<UINT>(h);
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_R8G8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;

    deviceContext().smaaEdges.Reset();
    deviceContext().smaaWeights.Reset();
    HRESULT hr = frame_calls::createCommittedResource(deviceContext().device, &heap, D3D12_HEAP_FLAG_NONE,
                                                      &desc,
                                                      D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                      IID_PPV_ARGS(&deviceContext().smaaEdges));
    if (FAILED(hr)) {
        return mcdr::err("smaaEnsureTargets",
                         "edges CreateCommittedResource hr=0x" + formatBackendResult(hr));
    }
    hr = frame_calls::createCommittedResource(deviceContext().device, &heap, D3D12_HEAP_FLAG_NONE, &desc,
                                              D3D12_RESOURCE_STATE_COMMON,
                                              nullptr, IID_PPV_ARGS(&deviceContext().smaaWeights));
    if (FAILED(hr)) {
        return mcdr::err("smaaEnsureTargets",
                         "weights CreateCommittedResource hr=0x" + formatBackendResult(hr));
    }
    deviceContext().device->CreateRenderTargetView(deviceContext().smaaEdges.Get(), nullptr,
                                                   deviceContext().smaaEdgesRtv);
    deviceContext().device->CreateRenderTargetView(deviceContext().smaaWeights.Get(), nullptr,
                                                   deviceContext().smaaWeightsRtv);
    deviceContext().smaaWidth = w;
    deviceContext().smaaHeight = h;
    gSmaaTargetsInSrvState = false;
    dbgLogInfo("SMAA intermediate targets %llux%llu (R8G8_UNORM) ready", static_cast<unsigned long long>(w),
               static_cast<unsigned long long>(h));
    return {};
}

constexpr D3D12_RESOURCE_STATES kSmaaLutReadyState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

mcdr::Result<void> smaaCreateLutTexture(const unsigned char* data, UINT width, UINT height, UINT srcRowBytes,
                                        DXGI_FORMAT format, ComPtr<ID3D12Resource>& out) {
    if (data == nullptr || width == 0 || height == 0 || srcRowBytes == 0) {
        return mcdr::err("smaaCreateLutTexture", "invalid LUT parameters");
    }
    const UINT rowPitch = (srcRowBytes + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1)
                          & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
    const UINT64 uploadBytes = static_cast<UINT64>(rowPitch) * height;

    D3D12_RESOURCE_DESC texDesc{};
    texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texDesc.Width = width;
    texDesc.Height = height;
    texDesc.DepthOrArraySize = 1;
    texDesc.MipLevels = 1;
    texDesc.Format = format;
    texDesc.SampleDesc.Count = 1;
    texDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    texDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

    D3D12_HEAP_PROPERTIES defaultHeap{};
    defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
    out.Reset();
    HRESULT hr = frame_calls::createCommittedResource(deviceContext().device, &defaultHeap,
                                                      D3D12_HEAP_FLAG_NONE, &texDesc,
                                                      D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                      IID_PPV_ARGS(&out));
    if (FAILED(hr)) {
        return mcdr::err("smaaCreateLutTexture",
                         "CreateCommittedResource(texture " + std::to_string(width) + "x"
                         + std::to_string(height) + ") hr=0x" + formatBackendResult(hr));
    }

    D3D12_RESOURCE_DESC upDesc{};
    upDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    upDesc.Width = uploadBytes;
    upDesc.Height = 1;
    upDesc.DepthOrArraySize = 1;
    upDesc.MipLevels = 1;
    upDesc.SampleDesc.Count = 1;
    upDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    upDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
    D3D12_HEAP_PROPERTIES upHeap{};
    upHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
    ComPtr<ID3D12Resource> upload;
    hr = frame_calls::createCommittedResource(deviceContext().device, &upHeap, D3D12_HEAP_FLAG_NONE, &upDesc,
                                              D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                              IID_PPV_ARGS(&upload));
    if (FAILED(hr)) {
        return mcdr::err("smaaCreateLutTexture",
                         "CreateCommittedResource(upload " + std::to_string(uploadBytes)
                         + "B) hr=0x" + formatBackendResult(hr));
    }
    void* mapped = nullptr;
    hr = upload->Map(0, nullptr, &mapped);
    if (FAILED(hr) || mapped == nullptr) {
        return mcdr::err("smaaCreateLutTexture", "upload Map hr=0x" + formatBackendResult(hr));
    }
    auto* dst = static_cast<unsigned char*>(mapped);
    for (UINT y = 0; y < height; ++y) {
        std::memcpy(dst + static_cast<SIZE_T>(y) * rowPitch,
                    data + static_cast<SIZE_T>(y) * srcRowBytes, srcRowBytes);
    }
    upload->Unmap(0, nullptr);

    ComPtr<ID3D12CommandAllocator> alloc;
    hr = deviceContext().device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
    if (FAILED(hr)) {
        return mcdr::err("smaaCreateLutTexture", "CreateCommandAllocator hr=0x" + formatBackendResult(hr));
    }
    ComPtr<ID3D12GraphicsCommandList> list;
    hr = deviceContext().device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                                   IID_PPV_ARGS(&list));
    if (FAILED(hr)) {
        return mcdr::err("smaaCreateLutTexture", "CreateCommandList hr=0x" + formatBackendResult(hr));
    }
    D3D12_TEXTURE_COPY_LOCATION srcLoc{};
    srcLoc.pResource = upload.Get();
    srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    srcLoc.PlacedFootprint.Offset = 0;
    srcLoc.PlacedFootprint.Footprint.Format = format;
    srcLoc.PlacedFootprint.Footprint.Width = width;
    srcLoc.PlacedFootprint.Footprint.Height = height;
    srcLoc.PlacedFootprint.Footprint.Depth = 1;
    srcLoc.PlacedFootprint.Footprint.RowPitch = rowPitch;
    D3D12_TEXTURE_COPY_LOCATION dstLoc{};
    dstLoc.pResource = out.Get();
    dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dstLoc.SubresourceIndex = 0;
    list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = out.Get();
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = kSmaaLutReadyState;
    frame_calls::resourceBarrier(list, 1, &barrier);
    hr = list->Close();
    if (FAILED(hr)) {
        return mcdr::err("smaaCreateLutTexture", "Close hr=0x" + formatBackendResult(hr));
    }
    ID3D12CommandList* lists[] = {list.Get()};
    frame_calls::executeCommandLists(deviceContext().queue, 1, lists);
    if (auto waited = deviceWaitIdle(); !waited) {
        return mcdr::err("smaaCreateLutTexture", "deviceWaitIdle: " + errorMessage(waited.error()));
    }
    return {};
}

mcdr::Result<void> smaaEnsureLuts() {
    if (deviceContext().smaaLutsReady) return {};
    if (!deviceContext().device || !deviceContext().queue) {
        return mcdr::err("smaaEnsureLuts", "device not initialized");
    }

    using namespace d3d12_mc::smaa_luts;
    ComPtr<ID3D12Resource> areaTex;
    ComPtr<ID3D12Resource> searchTex;
    if (auto r = smaaCreateLutTexture(kAreaTex, kAreaTexWidth, kAreaTexHeight,
                                      kAreaTexBytesPerPixel * kAreaTexWidth,
                                      DXGI_FORMAT_R8G8_UNORM, areaTex);
        !r) {
        return mcdr::err("smaaEnsureLuts", "AreaTex: " + errorMessage(r.error()));
    }
    if (auto r = smaaCreateLutTexture(kSearchTex, kSearchTexWidth, kSearchTexHeight,
                                      kSearchTexBytesPerPixel * kSearchTexWidth, DXGI_FORMAT_R8_UNORM,
                                      searchTex);
        !r) {
        return mcdr::err("smaaEnsureLuts", "SearchTex: " + errorMessage(r.error()));
    }
    deviceContext().smaaAreaTex = areaTex;
    deviceContext().smaaSearchTex = searchTex;
    deviceContext().smaaLutsReady = true;
    return {};
}

mcdr::Result<void> smaaEnsureWorldResult(const D3D12_RESOURCE_DESC& srcDesc) {
    if (!deviceContext().smaaRtvHeap) {
        return mcdr::err("smaaEnsureWorldResult", "RTV heap not created (smaaEnsureTargets must run first)");
    }
    if (deviceContext().smaaWorldResult && deviceContext().smaaWorldResultFormat == srcDesc.Format &&
        deviceContext().smaaWidth == srcDesc.Width && deviceContext().smaaHeight == srcDesc.Height) {
        return {};
    }

    D3D12_RESOURCE_DESC desc = srcDesc;
    desc.Alignment = 0;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;

    deviceContext().smaaWorldResult.Reset();
    const HRESULT hr = frame_calls::createCommittedResource(deviceContext().device,
                                                            &heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                            D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                            IID_PPV_ARGS(&deviceContext().smaaWorldResult));
    if (FAILED(hr)) {
        return mcdr::err("smaaEnsureWorldResult", "CreateCommittedResource hr=0x" + formatBackendResult(hr));
    }
    deviceContext().device->CreateRenderTargetView(deviceContext().smaaWorldResult.Get(), nullptr,
                                                   deviceContext().smaaWorldResultRtv);
    deviceContext().smaaWorldResultFormat = srcDesc.Format;
    dbgLogInfo("SMAA in-place result target %llux%llu (fmt=%d) ready",
               static_cast<unsigned long long>(srcDesc.Width),
               static_cast<unsigned long long>(srcDesc.Height), static_cast<int>(srcDesc.Format));
    return {};
}

mcdr::Result<void> smaaCompilePs(const wchar_t* shader, const char* debugName, const std::string& smProfile,
                                 std::vector<uint8_t>& dxilOut, const void*& code, SIZE_T& size) {
    code = nullptr;
    size = 0;
    if (smProfile.empty()) {
        return mcdr::err("smaaCompilePs", std::string(debugName) + ": " + sm69RequirementText());
    }
    auto r = compileHlslResource(shader, "main", "ps_" + smProfile, dxilOut);
    if (!r) {
        return mcdr::err("smaaCompilePs", std::string(debugName) + " (DXC): " + firstLine(r.error().message));
    }
    code = dxilOut.data();
    size = dxilOut.size();
    return {};
}

mcdr::Result<ComPtr<ID3D12PipelineState>> smaaCreatePso(const ComPtr<ID3D12RootSignature>& rootSig,
                                                        const void* vsCode, SIZE_T vsCodeSize,
                                                        const void* psCode, SIZE_T psCodeSize,
                                                        DXGI_FORMAT rtFormat) {
    D3D12_INPUT_ELEMENT_DESC ie[2] = {};
    ie[0].SemanticName = "POSITION";
    ie[0].SemanticIndex = 0;
    ie[0].Format = DXGI_FORMAT_R32G32_FLOAT;
    ie[0].InputSlot = 0;
    ie[0].AlignedByteOffset = 0;
    ie[0].InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
    ie[0].InstanceDataStepRate = 0;
    ie[1].SemanticName = "TEXCOORD";
    ie[1].SemanticIndex = 0;
    ie[1].Format = DXGI_FORMAT_R32G32_FLOAT;
    ie[1].InputSlot = 0;
    ie[1].AlignedByteOffset = 8;
    ie[1].InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
    ie[1].InstanceDataStepRate = 0;

    D3D12_RENDER_TARGET_BLEND_DESC rtBlend{};
    rtBlend.BlendEnable = FALSE;
    rtBlend.LogicOpEnable = FALSE;
    rtBlend.SrcBlend = D3D12_BLEND_ONE;
    rtBlend.DestBlend = D3D12_BLEND_ZERO;
    rtBlend.BlendOp = D3D12_BLEND_OP_ADD;
    rtBlend.SrcBlendAlpha = D3D12_BLEND_ONE;
    rtBlend.DestBlendAlpha = D3D12_BLEND_ZERO;
    rtBlend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    rtBlend.LogicOp = D3D12_LOGIC_OP_NOOP;
    rtBlend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

    D3D12_BLEND_DESC blendDesc{};
    blendDesc.AlphaToCoverageEnable = FALSE;
    blendDesc.IndependentBlendEnable = FALSE;
    blendDesc.RenderTarget[0] = rtBlend;

    D3D12_RASTERIZER_DESC rasterDesc{};
    rasterDesc.FillMode = D3D12_FILL_MODE_SOLID;
    rasterDesc.CullMode = D3D12_CULL_MODE_NONE;
    rasterDesc.FrontCounterClockwise = FALSE;
    rasterDesc.DepthBias = D3D12_DEFAULT_DEPTH_BIAS;
    rasterDesc.DepthBiasClamp = D3D12_DEFAULT_DEPTH_BIAS_CLAMP;
    rasterDesc.SlopeScaledDepthBias = D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS;
    rasterDesc.DepthClipEnable = TRUE;
    rasterDesc.MultisampleEnable = FALSE;
    rasterDesc.AntialiasedLineEnable = FALSE;

    D3D12_DEPTH_STENCIL_DESC dsDesc{};
    dsDesc.DepthEnable = FALSE;
    dsDesc.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    dsDesc.StencilEnable = FALSE;

    D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = rootSig.Get();
    psoDesc.VS = {vsCode, vsCodeSize};
    psoDesc.PS = {psCode, psCodeSize};
    psoDesc.InputLayout = {ie, 2};
    psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    psoDesc.NumRenderTargets = 1;
    psoDesc.RTVFormats[0] = rtFormat;
    psoDesc.DSVFormat = DXGI_FORMAT_UNKNOWN;
    psoDesc.SampleDesc.Count = 1;
    psoDesc.SampleMask = UINT_MAX;
    psoDesc.BlendState = blendDesc;
    psoDesc.RasterizerState = rasterDesc;
    psoDesc.DepthStencilState = dsDesc;
    psoDesc.Flags = static_cast<D3D12_PIPELINE_STATE_FLAGS>(0);

    ComPtr<ID3D12PipelineState> pso;
    HRESULT hr = deviceContext().device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&pso));
    if (FAILED(hr)) {
        dumpDeviceMessages();
        return mcdr::err("smaaCreatePso", "CreateGraphicsPipelineState hr=0x" + formatBackendResult(hr));
    }
    return pso;
}

mcdr::Result<void> smaaEnsurePipelines(DXGI_FORMAT rtFormat) {
    if (deviceContext().smaaPipelinesReady && deviceContext().smaaBlendFormat == rtFormat) {
        return {};
    }

    D3D12_DESCRIPTOR_RANGE ranges[3] = {};
    for (UINT i = 0; i < 3; ++i) {
        ranges[i].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        ranges[i].NumDescriptors = 1;
        ranges[i].BaseShaderRegister = i;
        ranges[i].RegisterSpace = 0;
        ranges[i].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    }
    D3D12_ROOT_PARAMETER params[3] = {};
    for (UINT i = 0; i < 3; ++i) {
        params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[i].DescriptorTable.NumDescriptorRanges = 1;
        params[i].DescriptorTable.pDescriptorRanges = &ranges[i];
        params[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    }

    D3D12_STATIC_SAMPLER_DESC staticSam[2] = {};
    staticSam[0].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    staticSam[0].AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    staticSam[0].AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    staticSam[0].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    staticSam[0].MipLODBias = 0.0f;
    staticSam[0].MaxAnisotropy = 1;
    staticSam[0].ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    staticSam[0].BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
    staticSam[0].MinLOD = 0.0f;
    staticSam[0].MaxLOD = D3D12_FLOAT32_MAX;
    staticSam[0].ShaderRegister = 0;
    staticSam[0].RegisterSpace = 0;
    staticSam[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    staticSam[1].Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    staticSam[1].AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    staticSam[1].AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    staticSam[1].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    staticSam[1].MipLODBias = 0.0f;
    staticSam[1].MaxAnisotropy = 1;
    staticSam[1].ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    staticSam[1].BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
    staticSam[1].MinLOD = 0.0f;
    staticSam[1].MaxLOD = D3D12_FLOAT32_MAX;
    staticSam[1].ShaderRegister = 1;
    staticSam[1].RegisterSpace = 0;
    staticSam[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_ROOT_SIGNATURE_DESC rsDesc{};
    rsDesc.NumParameters = 3;
    rsDesc.pParameters = params;
    rsDesc.NumStaticSamplers = 2;
    rsDesc.pStaticSamplers = staticSam;
    rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

    ComPtr<ID3DBlob> rsBlob, rsErr;
    HRESULT hr = D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1_0, &rsBlob, &rsErr);
    if (FAILED(hr)) {
        return mcdr::err("smaaEnsurePipelines", "SerializeRootSignature hr=0x" + formatBackendResult(hr));
    }
    ComPtr<ID3D12RootSignature> rootSig;
    hr = deviceContext().device->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
                                                     IID_PPV_ARGS(&rootSig));
    if (FAILED(hr)) {
        return mcdr::err("smaaEnsurePipelines", "CreateRootSignature hr=0x" + formatBackendResult(hr));
    }

    const std::string smProfile = graphicsShaderModelProfile();
    if (smProfile.empty()) {
        return mcdr::err("smaaEnsurePipelines", "smaaEnsurePipelines: " + sm69RequirementText());
    }
    std::vector<uint8_t> vsDxil;

    auto vsDxc = compileHlslResource(L"BLIT_VS", "main", "vs_" + smProfile, vsDxil);
    if (!vsDxc) {
        return mcdr::err("smaaEnsurePipelines", "smaa_vs (DXC): " + firstLine(vsDxc.error().message));
    }
    const void* vsCode = vsDxil.data();
    SIZE_T vsCodeSize = vsDxil.size();

    std::vector<uint8_t> edgeDxil, weightDxil, blendDxil, weightLutDxil;
    const void* edgeCode = nullptr;
    const void* weightCode = nullptr;
    const void* blendCode = nullptr;
    const void* weightLutCode = nullptr;
    SIZE_T edgeSize = 0, weightSize = 0, blendSize = 0, weightLutSize = 0;
    if (auto r = smaaCompilePs(L"SMAA_EDGE_PS", "smaa_edge_ps", smProfile, edgeDxil, edgeCode, edgeSize); !r) {
        return mcdr::err("smaaEnsurePipelines", errorMessage(r.error()));
    }
    if (auto r = smaaCompilePs(L"SMAA_WEIGHT_PS", "smaa_weight_ps", smProfile, weightDxil, weightCode,
                               weightSize);
        !r) {
        return mcdr::err("smaaEnsurePipelines", errorMessage(r.error()));
    }
    if (auto r = smaaCompilePs(L"SMAA_WEIGHT_LUT_PS", "smaa_weight_lut_ps", smProfile, weightLutDxil,
                               weightLutCode,
                               weightLutSize);
        !r) {
        return mcdr::err("smaaEnsurePipelines", errorMessage(r.error()));
    }
    if (auto r = smaaCompilePs(L"SMAA_BLEND_PS", "smaa_blend_ps", smProfile, blendDxil, blendCode, blendSize); !
        r) {
        return mcdr::err("smaaEnsurePipelines", errorMessage(r.error()));
    }

    auto edgePso = smaaCreatePso(rootSig, vsCode, vsCodeSize, edgeCode, edgeSize, DXGI_FORMAT_R8G8_UNORM);
    if (!edgePso) return mcdr::err("smaaEnsurePipelines", errorMessage(edgePso.error()));
    auto weightPso = smaaCreatePso(rootSig, vsCode, vsCodeSize, weightCode, weightSize,
                                   DXGI_FORMAT_R8G8_UNORM);
    if (!weightPso) return mcdr::err("smaaEnsurePipelines", errorMessage(weightPso.error()));
    auto weightLutPso =
        smaaCreatePso(rootSig, vsCode, vsCodeSize, weightLutCode, weightLutSize, DXGI_FORMAT_R8G8_UNORM);
    if (!weightLutPso) return mcdr::err("smaaEnsurePipelines", errorMessage(weightLutPso.error()));
    auto blendPso = smaaCreatePso(rootSig, vsCode, vsCodeSize, blendCode, blendSize, rtFormat);
    if (!blendPso) return mcdr::err("smaaEnsurePipelines", errorMessage(blendPso.error()));

    deviceContext().smaaRootSig = rootSig;
    deviceContext().smaaEdgePso = edgePso.value();
    deviceContext().smaaWeightPso = weightPso.value();
    deviceContext().smaaWeightLutPso = weightLutPso.value();
    deviceContext().smaaBlendPso = blendPso.value();
    deviceContext().smaaBlendFormat = rtFormat;
    deviceContext().smaaPipelinesReady = true;
    dbgLogInfo("SMAA pipelines ready (blend RTV fmt=%d, SM=%s)", static_cast<int>(rtFormat),
               smProfile.c_str());
    return {};
}

}

const char* antiAliasingName(int mode) {
    switch (mode) {
        case 0: return "OFF";
        case 1: return "SMAA";
        case 2: return "TAA";
        case 3: return "DLAA";
        default: return "UNKNOWN";
    }
}

thread_local std::string gAntiAliasingLastFailure;

std::string antiAliasingLastFailureText() {
    return gAntiAliasingLastFailure;
}

int antiAliasingMode() {
    return deviceContext().aaMode;
}

int setAntiAliasing(int mode) {
    if (mode < 0 || mode > 3) {
        dbgLogError("invalid anti-aliasing mode %d (valid: 0=OFF 1=SMAA 2=TAA 3=DLAA)", mode);
        return -1;
    }
    const int prev = deviceContext().aaMode;
    deviceContext().aaMode = mode;
    if (mode != prev) {
        gAntiAliasingLastFailure.clear();
        deviceContext().smaaDisabled = false;
        deviceContext().smaaUnavailableLogged = false;
        deviceContext().smaaAppliedFrames = 0;
        deviceContext().taaDisabled = false;
        deviceContext().taaUnavailableLogged = false;
        deviceContext().taaSharpenFallbackWarned = false;
        deviceContext().taaAppliedFrames = 0;
        deviceContext().taaHistoryValid = false;
    }
    if (mode != prev) {
        dbgLogInfo("anti-aliasing = %s (%s)", antiAliasingName(mode),
                   mode == 1
                       ? "SMAA, three passes in place after the world and before the GUI"
                       : mode == 2
                       ? "TAA, resolved natively after the world layer (RGBA16F history)"
                       : "no post-processing; plain blit");
    }
    return mode;
}

int applySmaaToTexture(CommandContext* ctx, Dx12Object* tex) {
    if (deviceContext().aaMode != 1) {
        return 0;
    }
    auto reject = [](const char* reason) {
        gAntiAliasingLastFailure = std::string("SMAA: ") + reason;
        dbgLogError("SMAA rejected: %s", gAntiAliasingLastFailure.c_str());
        return -1;
    };
    if (deviceContext().smaaDisabled) {
        return reject("disabled after a previous failure");
    }
    if (!ctx || !ctx->listOpen || !tex || !tex->resource) {
        return reject("missing command context or texture");
    }
    ID3D12GraphicsCommandList* cmd = ctx->commandList;
    if (cmd == nullptr) {
        return reject("missing command list");
    }
    const D3D12_RESOURCE_DESC srcDesc = tex->resource->GetDesc();
    const UINT64 srcW64 = srcDesc.Width;
    const UINT64 srcH64 = srcDesc.Height;
    if (srcW64 == 0 || srcH64 == 0) {
        return reject("texture has zero dimensions");
    }
    if (srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || srcDesc.SampleDesc.Count != 1) {
        if (!deviceContext().smaaUnavailableLogged) {
            deviceContext().smaaUnavailableLogged = true;
            dbgLogWarn("target is not a single-sampled 2D texture; skipping the in-place SMAA path");
        }
        return reject("target is not a single-sampled 2D texture");
    }
    DXGI_FORMAT srcFormat = srcDesc.Format;
    if (srcFormat == DXGI_FORMAT_UNKNOWN) {
        srcFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    }

    auto fail = [](const char* where, const std::string& what) {
        deviceContext().smaaDisabled = true;
        gAntiAliasingLastFailure = std::string("SMAA failed in ") + where + ": " + firstLine(what);
        dbgLogError("%s; SMAA disabled", gAntiAliasingLastFailure.c_str());
        return -1;
    };
    if (auto r = smaaEnsurePipelines(srcFormat); !r) {
        deviceContext().smaaUnavailableLogged = true;
        return fail("smaaEnsurePipelines", r.error().message);
    }
    if (!deviceContext().smaaLutsReady) {
        auto lut = smaaEnsureLuts();
        if (!lut && !deviceContext().smaaLutFallbackWarned) {
            deviceContext().smaaLutFallbackWarned = true;
            dbgLogWarn(
                "SMAA falling back to the analytic blending-weight shader; official LUTs unavailable: %s",
                firstLine(lut.error().message).c_str());
        }
    }
    const bool useLutWeights = deviceContext().smaaLutsReady && deviceContext().smaaWeightLutPso;
    if (!useLutWeights) {
        if (!deviceContext().smaaLutFallbackWarned) {
            deviceContext().smaaLutFallbackWarned = true;
            dbgLogWarn(
                "SMAA falling back to the analytic blending-weight shader (official LUTs unavailable)");
        }
    } else if (deviceContext().smaaAppliedFrames == 0 && !deviceContext().smaaLutReadyLogged) {
        deviceContext().smaaLutReadyLogged = true;
        dbgLogInfo("SMAA using the official AreaTex/SearchTex LUTs (160x560 RG8, 64x16 R8)");
    }
    if (auto r = smaaEnsureTargets(srcW64, srcH64); !r) {
        return fail("smaaEnsureTargets", r.error().message);
    }
    if (auto r = smaaEnsureWorldResult(srcDesc); !r) {
        return fail("smaaEnsureWorldResult", r.error().message);
    }
    if (auto r = initBlitPipeline(); !r) {
        return fail("initBlitPipeline", r.error().message);
    }
    const BlitPipeline* bp = getBlitPipeline();
    if (bp == nullptr) {
        return fail("getBlitPipeline", "blit pipeline unavailable");
    }

    const D3D12_VIEWPORT srcVp{0.0f, 0.0f, static_cast<FLOAT>(srcW64), static_cast<FLOAT>(srcH64), 0.0f,
                               1.0f};
    const D3D12_RECT srcSc{0, 0, static_cast<LONG>(srcW64), static_cast<LONG>(srcH64)};

    cmd->SetGraphicsRootSignature(deviceContext().smaaRootSig.Get());
    cmd->IASetVertexBuffers(0, 1, &bp->vbView);
    cmd->IASetIndexBuffer(&bp->ibView);
    cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    const D3D12_RESOURCE_STATES targetsPrev =
        gSmaaTargetsInSrvState ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COMMON;

    transitionTextureTo(ctx, tex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    transitionTo(ctx, deviceContext().smaaEdges.Get(), targetsPrev, D3D12_RESOURCE_STATE_RENDER_TARGET);
    cmd->OMSetRenderTargets(1, &deviceContext().smaaEdgesRtv, FALSE, nullptr);
    cmd->RSSetViewports(1, &srcVp);
    cmd->RSSetScissorRects(1, &srcSc);
    cmd->SetPipelineState(deviceContext().smaaEdgePso.Get());
    if (auto r = bindPostprocessTextures(ctx, cmd, {{tex->resource.Get(), srcFormat, 0}}); !r) {
        return fail("pass1.bind", r.error().message);
    }
    cmd->DrawIndexedInstanced(6, 1, 0, 0, 0);

    transitionTo(ctx, deviceContext().smaaEdges.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                 D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    transitionTo(ctx, deviceContext().smaaWeights.Get(), targetsPrev, D3D12_RESOURCE_STATE_RENDER_TARGET);
    cmd->OMSetRenderTargets(1, &deviceContext().smaaWeightsRtv, FALSE, nullptr);
    cmd->RSSetViewports(1, &srcVp);
    cmd->RSSetScissorRects(1, &srcSc);
    cmd->SetPipelineState(useLutWeights
                              ? deviceContext().smaaWeightLutPso.Get()
                              : deviceContext().smaaWeightPso.Get());
    auto weightBindings = useLutWeights
                              ? bindPostprocessTextures(ctx, cmd, {
                                                            {deviceContext().smaaEdges.Get(),
                                                             DXGI_FORMAT_R8G8_UNORM, 0},
                                                            {deviceContext().smaaAreaTex.Get(),
                                                             DXGI_FORMAT_R8G8_UNORM, 1},
                                                            {deviceContext().smaaSearchTex.Get(),
                                                             DXGI_FORMAT_R8_UNORM, 2}})
                              : bindPostprocessTextures(
                                  ctx, cmd, {{deviceContext().smaaEdges.Get(), DXGI_FORMAT_R8G8_UNORM, 0}});
    if (!weightBindings) return fail("pass2.bind", weightBindings.error().message);
    cmd->DrawIndexedInstanced(6, 1, 0, 0, 0);

    transitionTo(ctx, deviceContext().smaaWeights.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                 D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    gSmaaTargetsInSrvState = true;
    transitionTo(ctx, deviceContext().smaaWorldResult.Get(), D3D12_RESOURCE_STATE_COMMON,
                 D3D12_RESOURCE_STATE_RENDER_TARGET);
    cmd->OMSetRenderTargets(1, &deviceContext().smaaWorldResultRtv, FALSE, nullptr);
    cmd->RSSetViewports(1, &srcVp);
    cmd->RSSetScissorRects(1, &srcSc);
    cmd->SetPipelineState(deviceContext().smaaBlendPso.Get());
    if (auto r = bindPostprocessTextures(ctx, cmd, {
                                             {tex->resource.Get(), srcFormat, 0},
                                             {deviceContext().smaaWeights.Get(), DXGI_FORMAT_R8G8_UNORM,
                                              1}}); !r) {
        return fail("pass3.bind", r.error().message);
    }
    cmd->DrawIndexedInstanced(6, 1, 0, 0, 0);

    transitionTo(ctx, deviceContext().smaaWorldResult.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                 D3D12_RESOURCE_STATE_COPY_SOURCE);
    transitionTextureTo(ctx, tex, D3D12_RESOURCE_STATE_COPY_DEST);
    cmd->CopyResource(tex->resource.Get(), deviceContext().smaaWorldResult.Get());
    transitionTextureTo(ctx, tex, D3D12_RESOURCE_STATE_RENDER_TARGET);
    transitionTo(ctx, deviceContext().smaaWorldResult.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                 D3D12_RESOURCE_STATE_COMMON);

    ++deviceContext().smaaAppliedFrames;
    if (deviceContext().smaaAppliedFrames == 1) {
        dbgLogInfo("SMAA applied on the first frame: world layer %llux%llu anti-aliased in place (fmt=%d)",
                   static_cast<unsigned long long>(srcW64), static_cast<unsigned long long>(srcH64),
                   static_cast<int>(srcFormat));
    }
    gAntiAliasingLastFailure.clear();
    return 1;
}

namespace {

constexpr DXGI_FORMAT kTaaHistoryFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;

constexpr UINT kTaaParam32BitCount = 12;

bool gTaaHistoryInSrvState = false;

mcdr::Result<void> taaEnsurePipelines() {
    if (deviceContext().taaRootSig && deviceContext().taaPso) {
        return {};
    }

    D3D12_DESCRIPTOR_RANGE ranges[3] = {};
    for (UINT i = 0; i < 3; ++i) {
        ranges[i].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        ranges[i].NumDescriptors = 1;
        ranges[i].BaseShaderRegister = i + 1;
        ranges[i].RegisterSpace = 0;
        ranges[i].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    }
    D3D12_ROOT_PARAMETER params[4] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 0;
    params[0].Constants.RegisterSpace = 0;
    params[0].Constants.Num32BitValues = kTaaParam32BitCount;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    for (UINT i = 0; i < 3; ++i) {
        params[i + 1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[i + 1].DescriptorTable.NumDescriptorRanges = 1;
        params[i + 1].DescriptorTable.pDescriptorRanges = &ranges[i];
        params[i + 1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    }

    D3D12_ROOT_SIGNATURE_DESC rsDesc{};
    rsDesc.NumParameters = 4;
    rsDesc.pParameters = params;
    rsDesc.NumStaticSamplers = 0;
    rsDesc.pStaticSamplers = nullptr;
    rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

    ComPtr<ID3DBlob> rsBlob, rsErr;
    HRESULT hr = D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1_0, &rsBlob, &rsErr);
    if (FAILED(hr)) {
        return mcdr::err("taaEnsurePipelines", "SerializeRootSignature hr=0x" + formatBackendResult(hr));
    }
    ComPtr<ID3D12RootSignature> rootSig;
    hr = deviceContext().device->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
                                                     IID_PPV_ARGS(&rootSig));
    if (FAILED(hr)) {
        return mcdr::err("taaEnsurePipelines", "CreateRootSignature hr=0x" + formatBackendResult(hr));
    }

    const std::string smProfile = graphicsShaderModelProfile();
    if (smProfile.empty()) {
        return mcdr::err("taaEnsurePipelines", "taaEnsurePipelines: " + sm69RequirementText());
    }
    std::vector<uint8_t> vsDxil;

    auto vsDxc = compileHlslResource(L"BLIT_VS", "main", "vs_" + smProfile, vsDxil);
    if (!vsDxc) {
        return mcdr::err("taaEnsurePipelines", "taa_vs (DXC): " + firstLine(vsDxc.error().message));
    }
    const void* vsCode = vsDxil.data();
    SIZE_T vsCodeSize = vsDxil.size();

    std::vector<uint8_t> psDxil;
    const void* psCode = nullptr;
    SIZE_T psCodeSize = 0;
    if (auto r = smaaCompilePs(L"TAA_PS", "taa_ps", smProfile, psDxil, psCode, psCodeSize); !r) {
        return mcdr::err("taaEnsurePipelines", errorMessage(r.error()));
    }

    auto pso = smaaCreatePso(rootSig, vsCode, vsCodeSize, psCode, psCodeSize, kTaaHistoryFormat);
    if (!pso) {
        return mcdr::err("taaEnsurePipelines", errorMessage(pso.error()));
    }

    deviceContext().taaRootSig = rootSig;
    deviceContext().taaPso = pso.value();
    return {};
}

mcdr::Result<void> taaEnsureHistory(UINT64 w, UINT64 h) {
    if (deviceContext().taaHistory[0] && deviceContext().taaHistory[1] && deviceContext().taaWidth == w &&
        deviceContext().taaHeight == h) {
        return {};
    }
    deviceContext().taaHistory[0].Reset();
    deviceContext().taaHistory[1].Reset();
    deviceContext().taaHistoryRtv[0] = {};
    deviceContext().taaHistoryRtv[1] = {};
    deviceContext().taaRtvHeap.Reset();
    deviceContext().taaHistoryValid = false;
    gTaaHistoryInSrvState = false;

    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heapDesc.NumDescriptors = 2;
    heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    HRESULT hr = deviceContext().device->CreateDescriptorHeap(
        &heapDesc, IID_PPV_ARGS(&deviceContext().taaRtvHeap));
    if (FAILED(hr)) {
        return mcdr::err("taaEnsureHistory", "CreateDescriptorHeap(RTV) hr=0x" + formatBackendResult(hr));
    }
    const UINT rtvInc = deviceContext().device->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_CPU_DESCRIPTOR_HANDLE handle = deviceContext().taaRtvHeap->GetCPUDescriptorHandleForHeapStart();

    D3D12_RESOURCE_DESC texDesc{};
    texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texDesc.Alignment = 0;
    texDesc.Width = w;
    texDesc.Height = static_cast<UINT>(h);
    texDesc.DepthOrArraySize = 1;
    texDesc.MipLevels = 1;
    texDesc.Format = kTaaHistoryFormat;
    texDesc.SampleDesc.Count = 1;
    texDesc.SampleDesc.Quality = 0;
    texDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    texDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

    D3D12_HEAP_PROPERTIES heapProps{};
    heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;
    heapProps.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    heapProps.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    heapProps.CreationNodeMask = 1;
    heapProps.VisibleNodeMask = 1;

    for (int i = 0; i < 2; ++i) {
        hr = frame_calls::createCommittedResource(deviceContext().device, &heapProps, D3D12_HEAP_FLAG_NONE,
                                                  &texDesc,
                                                  D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                  IID_PPV_ARGS(&deviceContext().taaHistory[i]));
        if (FAILED(hr)) {
            return mcdr::err("taaEnsureHistory",
                             "CreateCommittedResource(history) hr=0x" + formatBackendResult(hr));
        }
        deviceContext().taaHistoryRtv[i] = handle;
        deviceContext().device->CreateRenderTargetView(deviceContext().taaHistory[i].Get(), nullptr, handle);
        handle.ptr += rtvInc;
    }
    deviceContext().taaWidth = w;
    deviceContext().taaHeight = h;
    return {};
}

}

int applyTaaToTexture(CommandContext* ctx, Dx12Object* scene, Dx12Object* motion, float jitterX,
                      float jitterY, float prevJitterX, float prevJitterY, float blend, int reset,
                      float sharpenAmount) {

    auto reject = [](const char* reason) {
        gAntiAliasingLastFailure = std::string("TAA: ") + reason;
        dbgLogError("TAA rejected: %s", gAntiAliasingLastFailure.c_str());
        return -1;
    };
    if (deviceContext().taaDisabled) {
        return reject("disabled after a previous failure");
    }
    if (!ctx || !ctx->listOpen || ctx->commandList == nullptr || !scene || !scene->resource || !motion) {
        return reject("missing command context, scene, or motion texture");
    }

    Dx12Object* motionTex = motion;
    if (motion->kind == Dx12Object::Kind::TextureView) {
        if (motion->sourceTexture == nullptr || !motion->sourceTexture->resource) {
            return reject("motion view has no source texture");
        }
        motionTex = motion->sourceTexture;
    } else if (!motion->resource) {
        return reject("motion texture has no resource");
    }

    ID3D12GraphicsCommandList* cmd = ctx->commandList;
    const D3D12_RESOURCE_DESC sceneDesc = scene->resource->GetDesc();
    const D3D12_RESOURCE_DESC motionDesc = motionTex->resource->GetDesc();
    if (sceneDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || sceneDesc.SampleDesc.Count != 1 ||
        motionDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || motionDesc.SampleDesc.Count != 1) {
        if (!deviceContext().taaUnavailableLogged) {
            deviceContext().taaUnavailableLogged = true;
            dbgLogWarn("TAA needs single-sampled 2D scene and motion textures; skipping TAA");
        }
        return reject("scene and motion must be single-sampled 2D textures");
    }
    const UINT64 w = sceneDesc.Width;
    const UINT64 h = sceneDesc.Height;
    if (w == 0 || h == 0 || motionDesc.Width != w || motionDesc.Height != h) {
        if (!deviceContext().taaUnavailableLogged) {
            deviceContext().taaUnavailableLogged = true;
            dbgLogWarn("TAA needs matching scene/motion sizes (%llux%llu vs %llux%llu); skipping TAA",
                       static_cast<unsigned long long>(w), static_cast<unsigned long long>(h),
                       static_cast<unsigned long long>(motionDesc.Width),
                       static_cast<unsigned long long>(motionDesc.Height));
        }
        return reject("scene and motion dimensions do not match");
    }
    DXGI_FORMAT sceneFormat = sceneDesc.Format;
    if (sceneFormat == DXGI_FORMAT_UNKNOWN) {
        sceneFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    }
    if (sceneFormat != DXGI_FORMAT_R8G8B8A8_UNORM) {
        if (!deviceContext().taaUnavailableLogged) {
            deviceContext().taaUnavailableLogged = true;
            dbgLogWarn("TAA needs an RGBA8 scene target (fmt=%d); skipping TAA",
                       static_cast<int>(sceneFormat));
        }
        return reject("scene target is not RGBA8");
    }

    auto fail = [](const char* where, const std::string& what) {
        deviceContext().taaDisabled = true;
        gAntiAliasingLastFailure = std::string("TAA failed in ") + where + ": " + firstLine(what);
        dbgLogError("%s; TAA disabled", gAntiAliasingLastFailure.c_str());
        return -1;
    };
    if (auto r = taaEnsurePipelines(); !r) {
        deviceContext().taaUnavailableLogged = true;
        return fail("taaEnsurePipelines", r.error().message);
    }
    if (auto r = taaEnsureHistory(w, h); !r) {
        deviceContext().taaUnavailableLogged = true;
        return fail("taaEnsureHistory", r.error().message);
    }
    if (auto r = initBlitPipeline(); !r) {
        return fail("initBlitPipeline", r.error().message);
    }
    const BlitPipeline* bp = getBlitPipeline();
    if (bp == nullptr) {
        return fail("getBlitPipeline", "blit pipeline unavailable");
    }

    const bool resetNow = reset != 0 || !deviceContext().taaHistoryValid;
    const int readIndex = deviceContext().taaReadIndex;
    const int writeIndex = deviceContext().taaWriteIndex;

    const D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<FLOAT>(w), static_cast<FLOAT>(h), 0.0f, 1.0f};
    const D3D12_RECT sc{0, 0, static_cast<LONG>(w), static_cast<LONG>(h)};

    const D3D12_RESOURCE_STATES historyPrev =
        gTaaHistoryInSrvState ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COMMON;

    transitionTextureTo(ctx, scene, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    transitionTo(ctx, deviceContext().taaHistory[readIndex].Get(), historyPrev,
                 D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    transitionTextureTo(ctx, motionTex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    transitionTo(ctx, deviceContext().taaHistory[writeIndex].Get(), historyPrev,
                 D3D12_RESOURCE_STATE_RENDER_TARGET);

    cmd->SetGraphicsRootSignature(deviceContext().taaRootSig.Get());
    cmd->SetPipelineState(deviceContext().taaPso.Get());
    cmd->IASetVertexBuffers(0, 1, &bp->vbView);
    cmd->IASetIndexBuffer(&bp->ibView);
    cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cmd->OMSetRenderTargets(1, &deviceContext().taaHistoryRtv[writeIndex], FALSE, nullptr);
    cmd->RSSetViewports(1, &vp);
    cmd->RSSetScissorRects(1, &sc);

    const float params[kTaaParam32BitCount] = {static_cast<float>(w),
                                               static_cast<float>(h),
                                               w == 0 ? 0.0f : 1.0f / static_cast<float>(w),
                                               h == 0 ? 0.0f : 1.0f / static_cast<float>(h),
                                               blend,
                                               resetNow ? 1.0f : 0.0f,
                                               jitterX,
                                               jitterY,
                                               prevJitterX,
                                               prevJitterY,
                                               0.0f,
                                               0.0f};
    cmd->SetGraphicsRoot32BitConstants(0, kTaaParam32BitCount, params, 0);

    if (auto r = bindPostprocessTextures(ctx, cmd, {
                                             {scene->resource.Get(), sceneFormat, 1},
                                             {deviceContext().taaHistory[readIndex].Get(), kTaaHistoryFormat,
                                              2},
                                             {motionTex->resource.Get(), motionTex->dxgiFormat, 3}}); !r) {
        return fail("pass1.bind", r.error().message);
    }
    cmd->DrawIndexedInstanced(6, 1, 0, 0, 0);

    Dx12Object historyObj{};
    historyObj.kind = Dx12Object::Kind::Texture;
    historyObj.resource = deviceContext().taaHistory[writeIndex];
    historyObj.dxgiFormat = kTaaHistoryFormat;
    bool filled = false;
    if (sharpenAmount > 0.001f) {
        auto sr = sharpenTextureToTexture(ctx, &historyObj, scene, sharpenAmount);
        if (sr) {
            filled = true;
        } else {
            return fail("pass2.sharpen", sr.error().message);
        }
    }
    if (!filled) {
        auto br = blitTextureToTexture(ctx, &historyObj, scene);
        if (!br) {
            return fail("pass2.blit", br.error().message);
        }
    }

    transitionTo(ctx, deviceContext().taaHistory[writeIndex].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                 D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    gTaaHistoryInSrvState = true;

    deviceContext().taaReadIndex = writeIndex;
    deviceContext().taaWriteIndex = readIndex;
    deviceContext().taaHistoryValid = true;
    ++deviceContext().taaAppliedFrames;
    if (deviceContext().taaAppliedFrames == 1) {
        dbgLogInfo("TAA applied on the first frame: %llux%llu, history RGBA16F double buffered, blend=%.3f",
                   static_cast<unsigned long long>(w), static_cast<unsigned long long>(h),
                   static_cast<double>(blend));
    }
    gAntiAliasingLastFailure.clear();
    return 1;
}

}
