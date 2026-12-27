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

namespace {

constexpr int32_t kMaxColorTargets = 8;
constexpr int32_t kMaxInputElements = 64;
constexpr int32_t kMaxPipelineBindings = 64;

constexpr auto kCreate = "mcdr_dx12CreateGraphicsPipeline";

using PipelinePtr = Dx12Pipeline;

}

extern "C" {

static PipelinePtr* createPipelineFromDescriptor(
    const mcdr_pipeline_desc* desc, int32_t byteSize, PipelineShaderSource source,
    mcdr::Result<void*> (*create)(const PipelineDesc&)) {
    using mcdr::abi::failWithPtr;
    using mcdr::abi::setLastErrorf;

    if (!desc) {
        return failWithPtr<PipelinePtr>(kCreate, "descriptor is null");
    }

    PipelineDesc d;
    d.shaderSource = source;
    if (byteSize < 0 || byteSize > 128 || byteSize % 4 != 0) {
        return failWithPtr<PipelinePtr>(kCreate, "invalid root constant size");
    }
    d.pushConstantBytes = static_cast<uint32_t>(byteSize);
    if ((desc->pipelineFlags & ~1u) != 0u) {
        return failWithPtr<PipelinePtr>(kCreate, "unsupported pipeline flags");
    }
    d.rasterMotion = (desc->pipelineFlags & 1u) != 0u;

    if (desc->vsLen < 0 || (desc->vsLen > 0 && desc->vsData == nullptr)) {
        return failWithPtr<PipelinePtr>(kCreate, "vsData/vsLen mismatch");
    }
    if (desc->psLen < 0 || (desc->psLen > 0 && desc->psData == nullptr)) {
        return failWithPtr<PipelinePtr>(kCreate, "psData/psLen mismatch");
    }
    if (source == PipelineShaderSource::Dxil &&
        (desc->vsLen == 0 || desc->vsLen > 64 * 1024 * 1024 || desc->psLen > 64 * 1024 * 1024)) {
        return failWithPtr<PipelinePtr>(kCreate, "invalid DXIL size");
    }
    if (desc->vsLen > 0) {
        const auto* first = static_cast<const uint8_t*>(desc->vsData);
        d.vsBytes.assign(first, first + desc->vsLen);
    }
    if (desc->psLen > 0) {
        const auto* first = static_cast<const uint8_t*>(desc->psData);
        d.psBytes.assign(first, first + desc->psLen);
    }

    if (desc->colorCount < 0 || desc->colorCount > kMaxColorTargets) {
        setLastErrorf(kCreate, "bad colorCount %d", static_cast<int>(desc->colorCount));
        return nullptr;
    }
    if (desc->colorCount > 0 && desc->colorTargets == nullptr) {
        return failWithPtr<PipelinePtr>(kCreate, "colorTargets is null");
    }
    d.colorCount = desc->colorCount;
    d.colorTargets.resize(static_cast<size_t>(desc->colorCount));
    for (int32_t i = 0; i < desc->colorCount; ++i) {
        const mcdr_color_target_desc& src = desc->colorTargets[i];
        PipelineDesc::ColorTarget& dst = d.colorTargets[static_cast<size_t>(i)];
        dst.format = src.format;
        dst.writeMask = src.writeMask;
        dst.blendEnabled = src.blendEnabled != 0;
        dst.srcColor = src.srcColor;
        dst.dstColor = src.dstColor;
        dst.colorOp = src.colorOp;
        dst.srcAlpha = src.srcAlpha;
        dst.dstAlpha = src.dstAlpha;
        dst.alphaOp = src.alphaOp;
    }

    d.hasDepth = desc->hasDepth != 0;
    if (d.hasDepth) {
        d.depthFormat = desc->depth.depthFormat;
        d.depthWrite = desc->depth.depthWrite != 0;
        d.depthCompareOp = desc->depth.depthCompareOp;
    }

    d.topology = desc->topology;
    d.cullEnabled = desc->cullEnabled != 0;
    d.polygonMode = desc->polygonMode;

    if (desc->inputElementCount < 0 || desc->inputElementCount > kMaxInputElements) {
        setLastErrorf(kCreate, "bad inputElementCount %d", static_cast<int>(desc->inputElementCount));
        return nullptr;
    }
    if (desc->inputElementCount > 0 && desc->inputElements == nullptr) {
        return failWithPtr<PipelinePtr>(kCreate, "inputElements is null");
    }
    d.inputElements.resize(static_cast<size_t>(desc->inputElementCount));
    for (int32_t i = 0; i < desc->inputElementCount; ++i) {
        const mcdr_input_element_desc& src = desc->inputElements[i];
        PipelineDesc::InputElement& dst = d.inputElements[static_cast<size_t>(i)];
        dst.location = src.location;
        dst.binding = src.binding;
        dst.format = src.format;
        dst.offset = src.offset;
        dst.stride = src.stride;
        dst.stepRate = src.stepRate;
        if (src.semanticName != nullptr && src.semanticName[0] != '\0') {
            dst.semanticName = src.semanticName;
        }
    }

    if (desc->bindingCount < 0 || desc->bindingCount > kMaxPipelineBindings) {
        setLastErrorf(kCreate, "bad bindingCount %d", static_cast<int>(desc->bindingCount));
        return nullptr;
    }
    if (desc->bindingCount > 0 && desc->bindings == nullptr) {
        return failWithPtr<PipelinePtr>(kCreate, "bindings is null");
    }
    d.bindings.resize(static_cast<size_t>(desc->bindingCount));
    for (int32_t i = 0; i < desc->bindingCount; ++i) {
        d.bindings[static_cast<size_t>(i)].type = desc->bindings[i].type;
        d.bindings[static_cast<size_t>(i)].reg = desc->bindings[i].reg;
    }

    const auto r = create(d);
    if (!r) {
        return failWithPtr<PipelinePtr>(kCreate, r.error().message);
    }
    return static_cast<PipelinePtr*>(*r);
}

PipelinePtr* MCDR_CALL mcdr_dx12CreateGraphicsPipeline(const mcdr_pipeline_desc* desc) {
    return mcdr_dx12CreateGraphicsPipelineWithConstants(desc, 0);
}

PipelinePtr* MCDR_CALL mcdr_dx12CreateGraphicsPipelineWithConstants(
    const mcdr_pipeline_desc* desc, int32_t byteSize) {
    return createPipelineFromDescriptor(desc, byteSize, PipelineShaderSource::Hlsl, createGraphicsPipeline);
}

PipelinePtr* MCDR_CALL mcdr_dx12CreateGraphicsPipelineDxil(const mcdr_pipeline_desc* desc) {
    return createPipelineFromDescriptor(desc, 0, PipelineShaderSource::Dxil, createGraphicsPipeline);
}

PipelinePtr* MCDR_CALL mcdr_dx12CreateComputePipelineDxil(const mcdr_pipeline_desc* desc) {
    return createPipelineFromDescriptor(desc, 0, PipelineShaderSource::Dxil, createComputePipelineDxil);
}

int32_t MCDR_CALL mcdr_dx12DispatchComputeDxil(mcdr_command_ctx* ctx, PipelinePtr* pipeline,
                                                const mcdr_binding_slot* bindings, int32_t count,
                                                int32_t x, int32_t y, int32_t z) {
    const auto result = dispatchComputeDxil(ctx, pipeline, bindings, count, x, y, z);
    if (!result) return mcdr::abi::failResult("mcdr_dx12DispatchComputeDxil", result.error());
    return 1;
}

void MCDR_CALL mcdr_dx12DestroyPipeline(PipelinePtr* pipeline) { destroyPipeline(pipeline); }

int32_t MCDR_CALL mcdr_dx12PushGraphicsConstants(mcdr_command_ctx* context, const void* data,
                                                 int32_t byteSize) {
    if (byteSize < 0 || byteSize > 128 || byteSize % 4 != 0) return -1;
    auto result = pushGraphicsConstants(context, data, static_cast<uint32_t>(byteSize));
    if (!result) return mcdr::abi::failResult("mcdr_dx12PushGraphicsConstants", result.error());
    return 1;
}

int32_t MCDR_CALL mcdr_dx12EnsureGraphicsState(mcdr_command_ctx* rawContext) {
    const auto result = ensureGraphicsState(rawContext);
    if (!result) return mcdr::abi::failResult("mcdr_dx12EnsureGraphicsState", result.error());
    return *result ? 2 : 1;
}

}
