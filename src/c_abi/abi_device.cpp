module;

#include "_d3d12_module_prelude.h"

module mcdr.abi.common;

#include "mcdr_abi.h"

import mcdr.d3d12.device;
import mcdr.d3d12.mesh;
import mcdr.d3d12.async_bundle;
import mcdr.d3d12.async_descriptor;
import mcdr.d3d12.async_executor;
import mcdr.d3d12.async_fence;

using namespace d3d12_mc;

extern "C" {

int32_t MCDR_CALL mcdr_dx12CreateDevice(char* buf, int32_t cap) {
    using mcdr::abi::writeString;

    const auto r = ensureDevice();
    if (!r) {
        return writeString("ERROR: " + r.error().message, buf, cap);
    }

    DeviceContext& ctx = deviceContext();
    std::string result = ctx.adapterName.empty() ? "<unknown adapter>" : ctx.adapterName;
    result += " (";
    result += featureLevelName(ctx.featureLevel);
    result += "; ";
    result += capabilitiesText(ctx.caps);
    result += ")";
    return writeString(result, buf, cap);
}

mcdr_object* MCDR_CALL mcdr_dx12CreateTexture(int32_t usage, int32_t format, int32_t width, int32_t height,
                                              int32_t depthOrLayers, int32_t mipLevels) {
    const auto r = createTexture(usage, format, width, height, depthOrLayers, mipLevels);
    if (!r) {
        return mcdr::abi::failWithPtr<Dx12Object>("mcdr_dx12CreateTexture", r.error().message);
    }
    return static_cast<mcdr_object*>(*r);
}

mcdr_object* MCDR_CALL mcdr_dx12CreateTexture3DV1(int32_t usage, int32_t format, int32_t width,
                                                   int32_t height, int32_t depth, int32_t levels) {
    const auto texture = createTexture(usage, format, width, height, depth, levels, D3D12_RESOURCE_DIMENSION_TEXTURE3D);
    if (!texture) return mcdr::abi::failWithPtr<Dx12Object>("mcdr_dx12CreateTexture3DV1", texture.error().message);
    return static_cast<mcdr_object*>(*texture);
}

int32_t MCDR_CALL mcdr_dx12ClearStorageV1(mcdr_command_ctx* ctx, mcdr_object* storage) {
    const auto result = clearStorage(ctx, storage);
    if (!result) return mcdr::abi::failResult("mcdr_dx12ClearStorageV1", result.error());
    return 1;
}

mcdr_object* MCDR_CALL mcdr_dx12CreateBuffer(int32_t usage, int64_t size) {
    const auto r = createBuffer(usage, size);
    if (!r) {
        return mcdr::abi::failWithPtr<Dx12Object>("mcdr_dx12CreateBuffer", r.error().message);
    }
    return static_cast<mcdr_object*>(*r);
}

mcdr_object* MCDR_CALL mcdr_dx12CreateCpuInitializedVertexPage(int64_t size) {
    constexpr int vertexCopySourceDestination = 32 | 8 | 16;
    const auto page = createBuffer(vertexCopySourceDestination, size, BufferPlacement::CpuInitializedVertex);
    if (!page) return mcdr::abi::failWithPtr<Dx12Object>("mcdr_dx12CreateCpuInitializedVertexPage",
                                                         page.error().message);
    return static_cast<mcdr_object*>(*page);
}

mcdr_object* MCDR_CALL mcdr_dx12CreateSampler(int32_t addressU, int32_t addressV, int32_t minFilter,
                                              int32_t magFilter, int32_t maxAnisotropy, float maxLod) {
    const auto r = createSampler(addressU, addressV, minFilter, magFilter, maxAnisotropy, maxLod);
    if (!r) {
        return mcdr::abi::failWithPtr<Dx12Object>("mcdr_dx12CreateSampler", r.error().message);
    }
    return static_cast<mcdr_object*>(*r);
}

mcdr_object* MCDR_CALL mcdr_dx12CreateSamplerWithMipBias(int32_t addressU, int32_t addressV,
                                                         int32_t minFilter,
                                                         int32_t magFilter, int32_t maxAnisotropy,
                                                         float maxLod, float mipLodBias) {
    const auto r = createSamplerWithMipBias(addressU, addressV, minFilter, magFilter, maxAnisotropy,
                                            maxLod, mipLodBias);
    if (!r) {
        return mcdr::abi::failWithPtr<Dx12Object>("mcdr_dx12CreateSamplerWithMipBias",
                                                  r.error().message);
    }
    return static_cast<mcdr_object*>(*r);
}

mcdr_object* MCDR_CALL mcdr_dx12CreateComparisonSampler(int32_t addressU, int32_t addressV,
                                                       int32_t minFilter, int32_t magFilter,
                                                       float maxLod, int32_t comparison) {
    constexpr auto entry = "mcdr_dx12CreateComparisonSampler";
    if (comparison < D3D12_COMPARISON_FUNC_NEVER || comparison > D3D12_COMPARISON_FUNC_ALWAYS) {
        return mcdr::abi::failWithPtr<Dx12Object>(entry, "invalid comparison function");
    }
    const auto sampler = createSamplerWithMipBias(addressU, addressV, minFilter, magFilter,
                                                  1, maxLod, 0.0f, comparison);
    if (!sampler) return mcdr::abi::failWithPtr<Dx12Object>(entry, sampler.error().message);
    return static_cast<mcdr_object*>(*sampler);
}

mcdr_object* MCDR_CALL mcdr_dx12CreateTextureView(mcdr_object* texture, int32_t baseMipLevel,
                                                  int32_t mipLevels) {
    const auto r = d3d12_mc::createTextureView(texture, baseMipLevel, mipLevels);
    if (!r) {
        return mcdr::abi::failWithPtr<Dx12Object>("mcdr_dx12CreateTextureView", r.error().message);
    }
    return static_cast<mcdr_object*>(*r);
}

void MCDR_CALL mcdr_dx12DestroyResource(mcdr_object* object) { d3d12_mc::destroyObject(object); }

mcdr_object* MCDR_CALL mcdr_dx12CreateComputePipeline(const void* dxil, int32_t dxilSize) {
    const auto r = createComputePipeline(dxil, dxilSize);
    if (!r) {
        return mcdr::abi::failWithPtr<Dx12Object>("mcdr_dx12CreateComputePipeline",
                                                  r.error().message);
    }
    return static_cast<mcdr_object*>(*r);
}

mcdr_object* MCDR_CALL mcdr_dx12CreateComputePipelineTexture3(const void* dxil, int32_t dxilSize) {
    return mcdr_dx12CreateComputePipelineShadingRate(dxil, dxilSize);
}

mcdr_object* MCDR_CALL mcdr_dx12CreateComputePipelineShadingRate(const void* dxil, int32_t dxilSize) {
    const auto r = createComputePipelineShadingRate(dxil, dxilSize);
    if (!r) {
        return mcdr::abi::failWithPtr<Dx12Object>("mcdr_dx12CreateComputePipelineShadingRate",
                                                  r.error().message);
    }
    return static_cast<mcdr_object*>(*r);
}

mcdr_object* MCDR_CALL mcdr_dx12CreateShadingRateImage(int32_t width, int32_t height) {
    const auto r = createShadingRateImage(width, height);
    if (!r) {
        return mcdr::abi::failWithPtr<Dx12Object>("mcdr_dx12CreateShadingRateImage",
                                                  r.error().message);
    }
    return static_cast<mcdr_object*>(*r);
}

void* MCDR_CALL mcdr_dx12MapBuffer(mcdr_object* buffer, int64_t offset, int64_t length, int32_t read,
                                   int32_t write, int64_t* outLength) {
    if (outLength) {
        *outLength = 0;
    }
    const auto r = d3d12_mc::mapBuffer(buffer, offset, length, read != 0, write != 0);
    if (!r) {
        mcdr::abi::failVoid("mcdr_dx12MapBuffer", r.error().message);
        return nullptr;
    }
    if (outLength) {
        *outLength = length;
    }
    return *r;
}

void MCDR_CALL mcdr_dx12UnmapBuffer(mcdr_object* buffer) { d3d12_mc::unmapBuffer(buffer); }

int32_t MCDR_CALL mcdr_dx12EnumerateAdapters(char* buf, int32_t cap) {
    return mcdr::abi::writeString(enumerateAdaptersJson(), buf, cap);
}

int32_t MCDR_CALL mcdr_dx12GetAdapterInfo(char* buf, int32_t cap) {
    const std::string json = adapterInfoJson();
    if (json.empty()) {
        return 0;
    }
    if (buf == nullptr || cap <= 0) {
        return static_cast<int32_t>(json.size()) + 1;
    }
    mcdr::abi::writeString(json, buf, cap);
    return static_cast<int32_t>(json.size());
}

int32_t MCDR_CALL mcdr_dx12ReadMemoryBudgetV1(uint64_t* words, int32_t count) {
    constexpr auto operation = "mcdr_dx12ReadMemoryBudgetV1";
    if (!words || count != MCDR_MEMORY_BUDGET_WORDS_V1) {
        return mcdr::abi::failWith(operation, "Invalid memory budget output");
    }
    const auto sample = readMemoryBudget();
    if (!sample) return mcdr::abi::failWith(operation, sample.error().message);
    const uint64_t values[] = {
        sample->physicalAvailable, sample->commitAvailable, sample->local.Budget, sample->local.CurrentUsage,
        sample->nonLocal.Budget, sample->nonLocal.CurrentUsage, sample->privateBytes, sample->workingSet,
        sample->terrainDefaultIdle, sample->terrainUploadIdle, sample->gpuUpload, sample->descriptorWrites
    };
    static_assert(std::size(values) == MCDR_MEMORY_BUDGET_WORDS_V1);
    std::ranges::copy(values, words);
    return 1;
}

uint64_t MCDR_CALL mcdr_dx12GetQueueHandle(void) { return getQueueHandle(); }

uint64_t MCDR_CALL mcdr_dx12GetDeviceHandle(void) {
    return getDeviceHandle();
}

void MCDR_CALL mcdr_dx12DestroyDevice(void) { destroyDevice(); }

int32_t MCDR_CALL mcdr_dx12DestroyDeviceChecked(void) {
    auto result = destroyDeviceChecked();
    if (!result) return mcdr::abi::failWith("mcdr_dx12DestroyDeviceChecked", result.error().message);
    return 1;
}

uint64_t MCDR_CALL mcdr_dx12CreateHiddenWindow(int32_t width, int32_t height) {
    return createHiddenWindow(width, height);
}

void MCDR_CALL mcdr_dx12DestroyHiddenWindow(uint64_t hwnd) {
    destroyHiddenWindow(hwnd);
}

}
