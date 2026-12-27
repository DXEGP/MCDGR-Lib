module;

#include "_d3d12_module_prelude.h"
#include "d3d12_frame_calls.h"
#include <cstring>
#include <limits>
#include <span>

module mcdr.abi.common;

#include "mcdr_abi.h"

import mcdr.d3d12.device;
import mcdr.d3d12.mesh;
import mcdr.d3d12.async_bundle;
import mcdr.d3d12.async_descriptor;
import mcdr.d3d12.async_executor;
import mcdr.d3d12.async_fence;
import mcdr.error;
import mcdr.render.vanilla;

using namespace d3d12_mc;

namespace {

thread_local std::vector<mcdr_binding_slot> gBindingScratch;
thread_local std::vector<mcdr_binding_slot> gInputBindingScratch;

class RasterInputScope {
public:
    explicit RasterInputScope(void* context) : context(context) {
    }

    ~RasterInputScope() {
        if (token) fail();
    }

    int begin(bool indexed, void* indirectCommands, const void* extraBindings = nullptr,
              uint32_t extraBindingCount = 0) {
        return vanilla::beginRasterInputPass(context, indexed ? 1u : 0u,
                                             indirectCommands, extraBindings, extraBindingCount, &token);
    }

    int beginPreparedBatch() {
        return vanilla::beginRasterInputPass(context, 1, nullptr, nullptr, 0, &token,
                                             vanilla::RasterInputSource::PreparedBatch);
    }

    mcdr::Result<void> beforeDraw() {
        if (!token) return {};
        return applyGraphicsInputReads(context);
    }

    void fail() {
        vanilla::failRasterInputPass(context);
        token = nullptr;
    }

    int finish() {
        const int result = vanilla::finishRasterInputPass(context, token);
        token = nullptr;
        return result;
    }

private:
    void* context;
    void* token = nullptr;
};

enum class RasterReads { Declared, Required };

template <typename Record>
int32_t recordRasterInputs(const char* operation, mcdr_command_ctx* context, bool indexed,
                           mcdr_object* indirectCommands, Record&& record,
                           RasterReads reads = RasterReads::Declared) {
    RasterInputScope inputs(context);
    const auto began = inputs.begin(indexed, indirectCommands);
    if (began < 0)
        return mcdr::abi::failWith(operation, vanilla::lastFailureText());
    if (began == 0 && reads == RasterReads::Required) {
        if (const auto collected = collectGraphicsInputs(context, indexed, indirectCommands); !collected) {
            inputs.fail();
            return mcdr::abi::failWith(operation, collected.error().message);
        }
        if (const auto applied = applyGraphicsInputReads(context); !applied) {
            inputs.fail();
            return mcdr::abi::failWith(operation, applied.error().message);
        }
    }
    if (const auto result = record(); !result) {
        inputs.fail();
        return mcdr::abi::failWith(operation, result.error().message);
    }
    if (inputs.finish() != 1)
        return mcdr::abi::failWith(operation, vanilla::lastFailureText());
    return 1;
}

constexpr auto replayOperation = "mcdr_dx12ReplayRenderPassV1";
constexpr uint32_t commandAlignment = 8;

template <typename Value>
Value readPassValue(const std::byte* payload, size_t offset = 0) {
    Value value;
    std::memcpy(&value, payload + offset, sizeof(value));
    return value;
}

int32_t replayPassCommand(mcdr_command_ctx* ctx, uint32_t opcode,
                          const std::byte* payload, uint32_t bytes) {
    switch (opcode) {
        case MCDR_PASS_PIPELINE_V1: {
            if (bytes != 12) break;
            const auto depth = readPassValue<int32_t>(payload, 8);
            if (depth < 0 || depth > 1) break;
            return mcdr_dx12SetPipeline(ctx, readPassValue<mcdr_pipeline*>(payload), depth);
        }
        case MCDR_PASS_SCISSOR_V1:
        case MCDR_PASS_VIEWPORT_V1: {
            if (bytes != 16) break;
            const auto setRectangle = opcode == MCDR_PASS_SCISSOR_V1
                ? mcdr_dx12SetScissor : mcdr_dx12SetViewport;
            return setRectangle(ctx, readPassValue<int32_t>(payload), readPassValue<int32_t>(payload, 4),
                                readPassValue<int32_t>(payload, 8), readPassValue<int32_t>(payload, 12));
        }
        case MCDR_PASS_VERTEX_BUFFER_V1:
            if (bytes != 32) break;
            return mcdr_dx12SetVertexBufferRangeV1(
                ctx, readPassValue<int32_t>(payload, 24), readPassValue<mcdr_object*>(payload),
                readPassValue<int64_t>(payload, 8), readPassValue<int64_t>(payload, 16),
                readPassValue<int32_t>(payload, 28));
        case MCDR_PASS_INDEX_BUFFER_V1: {
            if (bytes != 12) break;
            const auto type = readPassValue<int32_t>(payload, 8);
            if (type < 0 || type > 1) break;
            return mcdr_dx12SetIndexBuffer(ctx, readPassValue<mcdr_object*>(payload), type);
        }
        case MCDR_PASS_DESCRIPTORS_V1:
            static_assert(commandAlignment % alignof(mcdr_binding_slot) == 0);
            if (bytes == 0 || bytes % sizeof(mcdr_binding_slot) != 0) break;
            return mcdr_dx12PushDescriptors(ctx, reinterpret_cast<const mcdr_binding_slot*>(payload),
                                           static_cast<int32_t>(bytes / sizeof(mcdr_binding_slot)));
        case MCDR_PASS_CONSTANTS_V1:
            if (bytes == 0 || bytes % sizeof(uint32_t) != 0 || bytes > INT32_MAX) break;
            return mcdr_dx12PushGraphicsConstants(ctx, payload, static_cast<int32_t>(bytes));
        case MCDR_PASS_DRAW_V1:
            if (bytes != 16) break;
            return mcdr_dx12Draw(ctx, readPassValue<int32_t>(payload), readPassValue<int32_t>(payload, 4),
                                 readPassValue<int32_t>(payload, 8), readPassValue<int32_t>(payload, 12));
        case MCDR_PASS_DRAW_INDEXED_V1:
            if (bytes != 20) break;
            return mcdr_dx12DrawIndexed(
                ctx, readPassValue<int32_t>(payload), readPassValue<int32_t>(payload, 4),
                readPassValue<int32_t>(payload, 8), readPassValue<int32_t>(payload, 12),
                readPassValue<int32_t>(payload, 16));
        case MCDR_PASS_INDIRECT_V1: {
            if (bytes != 24) break;
            const auto indexed = readPassValue<int32_t>(payload, 20);
            const auto count = readPassValue<int32_t>(payload, 16);
            if (indexed < 0 || indexed > 1 || count <= 0) break;
            const auto draw = indexed == 1 ? mcdr_dx12DrawIndexedIndirect : mcdr_dx12DrawIndirect;
            return draw(ctx, readPassValue<mcdr_object*>(payload), readPassValue<int64_t>(payload, 8), count);
        }
        case MCDR_PASS_TERRAIN_LAYER_V1: {
            if (bytes != sizeof(uint64_t)) break;
            auto* layer = readPassValue<void*>(payload);
            if (!layer) break;
            return mcdr_dx12DrawTerrainWorkGraphLayer(ctx, layer);
        }
        case MCDR_PASS_MULTI_DRAW_V1: {
            constexpr uint32_t prefixBytes = 12;
            if (bytes <= prefixBytes) break;
            const auto indexed = readPassValue<int32_t>(payload, 8);
            if (indexed < 0 || indexed > 1) break;
            const auto stride = static_cast<uint32_t>(indexed + 2) * sizeof(int32_t);
            const auto drawBytes = bytes - prefixBytes;
            if (drawBytes % stride != 0) break;
            const auto draw = indexed == 1 ? mcdr_dx12MultiDrawIndexedPacked : mcdr_dx12MultiDrawPacked;
            return draw(ctx, reinterpret_cast<const int32_t*>(payload + prefixBytes),
                        readPassValue<int32_t>(payload), readPassValue<int32_t>(payload, 4),
                        static_cast<int32_t>(drawBytes / stride));
        }
        default:
            return mcdr::abi::failWith(replayOperation, "Unknown render pass opcode");
    }
    return mcdr::abi::failWith(replayOperation, "Invalid render pass command payload");
}

int32_t replayDrawRun(mcdr_command_ctx* ctx, uint32_t opcode, uint32_t payloadBytes, uint32_t step,
                      const std::byte*& command, uint32_t& bytes) {
    const bool indexed = opcode == MCDR_PASS_DRAW_INDEXED_V1;
    frame_calls::record(FrameCall::DrawRunBatches);
    const auto operation = indexed ? "mcdr_dx12DrawIndexed" : "mcdr_dx12Draw";
    return recordRasterInputs(operation, ctx, indexed, nullptr, [&]() -> mcdr::Result<void> {
        do {
            const auto* payload = command + commandAlignment;
            const auto count = readPassValue<uint32_t>(payload);
            const auto instances = readPassValue<uint32_t>(payload, 4);
            const auto result = indexed
                ? drawIndexedInstanced(ctx, count, instances, readPassValue<int32_t>(payload, 8),
                                       readPassValue<int32_t>(payload, 12), readPassValue<uint32_t>(payload, 16))
                : drawInstanced(ctx, count, instances, readPassValue<uint32_t>(payload, 8),
                                readPassValue<uint32_t>(payload, 12));
            if (!result) return result;
            command += step;
            bytes -= step;
        } while (bytes >= step && readPassValue<uint32_t>(command) == opcode &&
                 readPassValue<uint32_t>(command, 4) == payloadBytes);
        return {};
    });
}

int32_t replayPassCommands(mcdr_command_ctx* ctx, const void* commands, uint32_t bytes) {
    if (bytes == 0) return 1;
    if (!commands || reinterpret_cast<uintptr_t>(commands) % commandAlignment != 0 ||
        bytes % commandAlignment != 0)
        return mcdr::abi::failWith(replayOperation, "Invalid render pass stream alignment");

    const auto* command = static_cast<const std::byte*>(commands);
    while (bytes != 0) {
        const auto opcode = readPassValue<uint32_t>(command);
        const auto payloadBytes = readPassValue<uint32_t>(command, 4);
        const auto available = bytes - commandAlignment;
        if (payloadBytes > available)
            return mcdr::abi::failWith(replayOperation, "Truncated render pass command");
        const auto alignedPayloadBytes = (payloadBytes + commandAlignment - 1) & ~(commandAlignment - 1);
        const auto step = commandAlignment + alignedPayloadBytes;
        // A draw with storage writes can require ordering against the next draw.
        if (bytes - step >= step &&
            ((opcode == MCDR_PASS_DRAW_V1 && payloadBytes == 16) ||
             (opcode == MCDR_PASS_DRAW_INDEXED_V1 && payloadBytes == 20)) &&
            ctx->currentPipeline && !ctx->currentPipeline->writesStorage &&
            readPassValue<uint32_t>(command, step) == opcode &&
            readPassValue<uint32_t>(command, step + 4) == payloadBytes) {
            if (const auto result = replayDrawRun(ctx, opcode, payloadBytes, step, command, bytes); result != 1)
                return result;
            continue;
        }
        const auto* payload = command + commandAlignment;
        const auto result = replayPassCommand(ctx, opcode, payload, payloadBytes);
        if (result != 1) return result;
        command += step;
        bytes -= step;
    }
    return 1;
}

}

extern "C" {

int32_t MCDR_CALL mcdr_dx12ReplayRenderPassV1(
    mcdr_command_ctx* ctx, const void* commands, uint32_t bytes, uint32_t replay, void* declaredPass) {
    frame_calls::record(FrameCall::ReplayCalls);
    frame_calls::record(FrameCall::ReplayBytes, bytes);
    const frame_calls::Duration timing(FrameCall::ReplayNanos);
    if (!ctx || !ctx->listOpen || !ctx->inRenderPass)
        return mcdr::abi::failWith(replayOperation, "No render pass is open");
    if (replay > MCDR_PASS_END_V1 || (replay == MCDR_PASS_CONTINUE_V1 && declaredPass))
        return mcdr::abi::failWith(replayOperation, "Invalid render pass replay mode");

    auto result = ctx->recordingFailed.load(std::memory_order_acquire)
        ? mcdr::abi::failWith(replayOperation, "Render pass recording was already rejected")
        : replayPassCommands(ctx, commands, bytes);
    if (replay == MCDR_PASS_END_V1) {
        if (const auto ended = endRenderPass(ctx); !ended && result == 1)
            result = mcdr::abi::failWith(replayOperation, ended.error().message);
        if (result == 1 && declaredPass && mcdr_dx12VanillaFinishDeclaredPass(ctx, declaredPass) != 1)
            result = 0;
    }
    if (result != 1) ctx->recordingFailed.store(true, std::memory_order_release);
    return result;
}

int32_t MCDR_CALL mcdr_dx12SetAdditionalColorTarget(mcdr_command_ctx* ctx, mcdr_object* target) {
    if (const auto result = setAdditionalColorTarget(ctx, target); !result)
        return mcdr::abi::failWith("mcdr_dx12SetAdditionalColorTarget", result.error().message);
    if (target && vanilla::declareAdditionalRasterAttachment(ctx, target) != 1) {
        vanilla::failRasterInputPass(ctx);
        return mcdr::abi::failWith("mcdr_dx12SetAdditionalColorTarget", vanilla::lastFailureText());
    }
    return 1;
}

int32_t MCDR_CALL mcdr_dx12SetRasterMotionTarget(
    mcdr_command_ctx* ctx, mcdr_object* worldColor, mcdr_object* worldDepth, mcdr_object* motion) {
    if (const auto result = setRasterMotionTarget(ctx, worldColor, worldDepth, motion); !result) {
        return mcdr::abi::failWith("mcdr_dx12SetRasterMotionTarget", result.error().message);
    }
    return 1;
}

int32_t MCDR_CALL mcdr_dx12SetPipeline(mcdr_command_ctx* ctx, mcdr_pipeline* pipeline, int32_t hasDepth) {
    if (const auto r = setPipeline(ctx, pipeline, hasDepth != 0); !r) {
        return mcdr::abi::failWith("mcdr_dx12SetPipeline", r.error().message);
    }
    return 1;
}

int32_t MCDR_CALL mcdr_dx12SetScissor(mcdr_command_ctx* ctx, int32_t x, int32_t y, int32_t width,
                                      int32_t height) {
    if (const auto r = setScissor(ctx, x, y, width, height); !r) {
        return mcdr::abi::failWith("mcdr_dx12SetScissor", r.error().message);
    }
    return 1;
}

int32_t MCDR_CALL mcdr_dx12SetViewport(mcdr_command_ctx* ctx, int32_t x, int32_t y, int32_t width,
                                       int32_t height) {
    if (const auto r = setViewport(ctx, x, y, width, height); !r) {
        return mcdr::abi::failWith("mcdr_dx12SetViewport", r.error().message);
    }
    return 1;
}

int32_t MCDR_CALL mcdr_dx12SetVertexBuffer(mcdr_command_ctx* ctx, int32_t slot, mcdr_object* buffer,
                                           int64_t offset, int32_t stride) {
    if (const auto r = setVertexBuffer(ctx, slot, buffer, offset, stride); !r) {
        return mcdr::abi::failWith("mcdr_dx12SetVertexBuffer", r.error().message);
    }
    return 1;
}

int32_t MCDR_CALL mcdr_dx12SetVertexBufferRangeV1(mcdr_command_ctx* ctx, int32_t slot, mcdr_object* buffer,
                                                  int64_t offset, int64_t length, int32_t stride) {
    if (length <= 0) return mcdr::abi::failWith("mcdr_dx12SetVertexBufferRangeV1", "Vertex range is empty");
    if (const auto result = setVertexBuffer(ctx, slot, buffer, offset, stride, length); !result)
        return mcdr::abi::failWith("mcdr_dx12SetVertexBufferRangeV1", result.error().message);
    return 1;
}

int32_t MCDR_CALL mcdr_dx12SetIndexBuffer(mcdr_command_ctx* ctx, mcdr_object* buffer, int32_t indexType) {
    if (const auto r = setIndexBuffer(ctx, buffer, indexType); !r) {
        return mcdr::abi::failWith("mcdr_dx12SetIndexBuffer", r.error().message);
    }
    return 1;
}

int32_t MCDR_CALL mcdr_dx12PushDescriptors(mcdr_command_ctx* ctx, const mcdr_binding_slot* bindings,
                                           int32_t count) {
    if (count <= 0) {
        return 1;
    }
    if (bindings == nullptr) {
        return mcdr::abi::failWith("mcdr_dx12PushDescriptors", "bindings is null");
    }

    if (const auto r = pushDescriptors(ctx, bindings, static_cast<UINT>(count)); !r) {
        return mcdr::abi::failWith("mcdr_dx12PushDescriptors", r.error().message);
    }
    return 1;
}

int32_t MCDR_CALL mcdr_dx12DrawIndexed(mcdr_command_ctx* ctx, int32_t indexCount, int32_t instanceCount,
                                       int32_t firstIndex, int32_t baseVertex, int32_t firstInstance) {
    return recordRasterInputs("mcdr_dx12DrawIndexed", ctx, true, nullptr, [&] {
        return drawIndexedInstanced(ctx, static_cast<UINT>(indexCount),
                                    static_cast<UINT>(instanceCount), firstIndex,
                                    baseVertex, static_cast<UINT>(firstInstance));
    });
}

int32_t MCDR_CALL mcdr_dx12Draw(mcdr_command_ctx* ctx, int32_t vertexCount, int32_t instanceCount,
                                int32_t firstVertex, int32_t firstInstance) {
    return recordRasterInputs("mcdr_dx12Draw", ctx, false, nullptr, [&] {
        return drawInstanced(ctx, static_cast<UINT>(vertexCount),
                             static_cast<UINT>(instanceCount), static_cast<UINT>(firstVertex),
                             static_cast<UINT>(firstInstance));
    });
}

int32_t MCDR_CALL mcdr_dx12MultiDrawIndexedPacked(mcdr_command_ctx* ctx, const int32_t* drawParameters,
                                                  int32_t instanceCount, int32_t firstInstance,
                                                  int32_t drawCount) {
    if (drawCount < 0 || (drawCount > 0 && drawParameters == nullptr)) {
        return mcdr::abi::failWith("mcdr_dx12MultiDrawIndexedPacked", "invalid draw array");
    }
    if (drawCount == 0) return 1;
    return recordRasterInputs("mcdr_dx12MultiDrawIndexedPacked", ctx, true, nullptr,
                              [&]() -> mcdr::Result<void> {
                                  for (int32_t drawIndex = 0; drawIndex < drawCount; ++drawIndex) {
                                      const int32_t* draw =
                                          drawParameters + static_cast<size_t>(drawIndex) * 3;
                                      if (auto result = drawIndexedInstanced(ctx, static_cast<UINT>(draw[1]),
                                          static_cast<UINT>(instanceCount), draw[0],
                                          draw[2], static_cast<UINT>(firstInstance)); !result)
                                          return result;
                                  }
                                  return {};
                              });
}

int32_t MCDR_CALL mcdr_dx12MultiDrawBound(
    mcdr_command_ctx* ctx, int32_t indexed, const int32_t* drawParameters,
    int32_t instanceCount, int32_t firstInstance, int32_t drawCount,
    const mcdr_binding_slot* sharedBindings, int32_t bindingCount,
    const int32_t* overrideIndices, int32_t overrideCount,
    const mcdr_binding_slot* drawBindings) {
    constexpr auto operation = "mcdr_dx12MultiDrawBound";
    if ((indexed != 0 && indexed != 1) || drawCount < 0 || bindingCount < 0 ||
        overrideCount < 0 || overrideCount > bindingCount || instanceCount < 0 || firstInstance < 0) {
        return mcdr::abi::failWith(operation, "invalid draw mode or array counts");
    }
    if (drawCount == 0) return 1;
    if (!ctx || !drawParameters || (bindingCount > 0 && !sharedBindings) ||
        (overrideCount > 0 && (!overrideIndices || !drawBindings))) {
        return mcdr::abi::failWith(operation, "missing context, draw array, or bindings");
    }
    const auto draws = static_cast<size_t>(drawCount);
    const auto bindings = static_cast<size_t>(bindingCount);
    const auto overrides = static_cast<size_t>(overrideCount);
    constexpr size_t maximumBytes = std::numeric_limits<size_t>::max();
    if (draws > maximumBytes / (3 * sizeof(int32_t)) ||
        bindings > maximumBytes / sizeof(mcdr_binding_slot) ||
        (overrides != 0 && draws > maximumBytes / sizeof(mcdr_binding_slot) / overrides)) {
        return mcdr::abi::failWith(operation, "draw or binding array size overflow");
    }
    for (size_t drawIndex = 0; drawIndex < draws; ++drawIndex) {
        const int32_t* draw = drawParameters + drawIndex * 3;
        if (draw[0] < 0 || draw[1] < 0) {
            return mcdr::abi::failWith(operation, "draw first or count is negative");
        }
    }
    for (size_t bindingIndex = 0; bindingIndex < bindings; ++bindingIndex) {
        if (sharedBindings[bindingIndex].type < 0 || sharedBindings[bindingIndex].type > 2) {
            return mcdr::abi::failWith(operation, "unknown shared binding type");
        }
    }
    for (size_t overrideIndex = 0; overrideIndex < overrides; ++overrideIndex) {
        if (overrideIndices[overrideIndex] < 0 || overrideIndices[overrideIndex] >= bindingCount) {
            return mcdr::abi::failWith(operation, "binding override index is out of range");
        }
    }
    for (size_t bindingIndex = 0; bindingIndex < draws * overrides; ++bindingIndex) {
        const auto& binding = drawBindings[bindingIndex];
        if (binding.type < 0 || binding.type > 2) {
            return mcdr::abi::failWith(operation, "unknown per-draw binding type");
        }
        const auto slot = static_cast<size_t>(overrideIndices[bindingIndex % overrides]);
        if (binding.type != sharedBindings[slot].type) {
            return mcdr::abi::failWith(operation, "binding override changes the shared binding layout");
        }
    }
    std::span<const mcdr_binding_slot> packet{sharedBindings, bindings};
    if (overrides != 0) {
        gBindingScratch.assign(packet.begin(), packet.end());
        packet = gBindingScratch;
    }
    gInputBindingScratch.clear();
    for (size_t drawIndex = 0; drawIndex < draws; ++drawIndex) {
        for (size_t overrideIndex = 0; overrideIndex < overrides; ++overrideIndex) {
            bool replaced = false;
            for (size_t later = overrideIndex + 1; later < overrides; ++later) {
                if (overrideIndices[later] == overrideIndices[overrideIndex]) {
                    replaced = true;
                    break;
                }
            }
            if (replaced) continue;
            gInputBindingScratch.push_back(drawBindings[drawIndex * overrides + overrideIndex]);
        }
    }
    if (gInputBindingScratch.size() > UINT32_MAX)
        return mcdr::abi::failWith(operation, "input binding union exceeds native limits");
    for (size_t overrideIndex = 0; overrideIndex < overrides; ++overrideIndex) {
        gBindingScratch[static_cast<size_t>(overrideIndices[overrideIndex])] = drawBindings[overrideIndex];
    }
    if (const auto pushed = pushDescriptors(ctx, packet.data(), static_cast<UINT>(packet.size())); !pushed)
        return mcdr::abi::failWith(operation, pushed.error().message);
    RasterInputScope inputs(ctx);
    if (inputs.begin(indexed != 0, nullptr, gInputBindingScratch.data(),
                     static_cast<uint32_t>(gInputBindingScratch.size())) < 0)
        return mcdr::abi::failWith(operation, vanilla::lastFailureText());
    for (size_t drawIndex = 0; drawIndex < draws; ++drawIndex) {
        if (drawIndex != 0 && overrides != 0) {
            for (size_t overrideIndex = 0; overrideIndex < overrides; ++overrideIndex) {
                gBindingScratch[static_cast<size_t>(overrideIndices[overrideIndex])] =
                    drawBindings[drawIndex * overrides + overrideIndex];
            }
            if (const auto result = pushDescriptors(ctx, packet.data(), static_cast<UINT>(packet.size())); !
                result) {
                inputs.fail();
                return mcdr::abi::failWith(operation, result.error().message);
            }
            // Overrides can narrow a buffer state after beginRasterInputPass froze the read union.
            if (const auto ready = inputs.beforeDraw(); !ready) {
                inputs.fail();
                return mcdr::abi::failWith(operation, ready.error().message);
            }
        }
        const int32_t* draw = drawParameters + drawIndex * 3;
        const auto result = indexed != 0
                                ? drawIndexedInstanced(ctx, static_cast<UINT>(draw[1]),
                                                       static_cast<UINT>(instanceCount), draw[0],
                                                       draw[2], static_cast<UINT>(firstInstance))
                                : drawInstanced(ctx, static_cast<UINT>(draw[1]),
                                                static_cast<UINT>(instanceCount), static_cast<UINT>(draw[0]),
                                                static_cast<UINT>(firstInstance));
        if (!result) {
            inputs.fail();
            return mcdr::abi::failWith(operation, result.error().message);
        }
    }
    if (inputs.finish() != 1) return mcdr::abi::failWith(operation, vanilla::lastFailureText());
    return 1;
}

int32_t MCDR_CALL mcdr_dx12DrawIndexedBatchV1(
    mcdr_command_ctx* ctx, const mcdr_indexed_draw_v1* draws, int32_t drawCount, int32_t vertexStride,
    const mcdr_binding_slot* sharedBindings, int32_t bindingCount, const int32_t* constantSlots,
    int32_t constantCount, const mcdr_constant_buffer_range_v1* constants) {
    constexpr auto operation = "mcdr_dx12DrawIndexedBatchV1";
    if (drawCount < 0 || vertexStride <= 0 || bindingCount < 0 || bindingCount > D3D12_MAX_ROOT_COST ||
        constantCount < 0 || constantCount > bindingCount) {
        return mcdr::abi::failWith(operation, "Invalid batch configuration");
    }
    if (drawCount == 0) return 1;
    if (!draws || (bindingCount != 0 && !sharedBindings) ||
        (constantCount != 0 && (!constantSlots || !constants))) {
        return mcdr::abi::failWith(operation, "Missing batch array");
    }
    const auto drawSize = static_cast<size_t>(drawCount);
    const auto constantSize = static_cast<size_t>(constantCount);
    constexpr auto maximumBytes = std::numeric_limits<size_t>::max();
    if (drawSize > maximumBytes / sizeof(*draws) ||
        (constantSize && drawSize > maximumBytes / sizeof(*constants) / constantSize)) {
        return mcdr::abi::failWith(operation, "Batch array size overflow");
    }
    IndexedDrawBatch batch{{draws, drawSize}, {constantSlots, constantSize},
                           {constants, drawSize * constantSize}, static_cast<UINT>(vertexStride)};
    if (const auto prepared = prepareIndexedDrawBatch(ctx, batch, sharedBindings,
            static_cast<UINT>(bindingCount)); !prepared) {
        return mcdr::abi::failWith(operation, prepared.error().message);
    }
    RasterInputScope inputs(ctx);
    const auto reject = [&](const std::string& message) {
        ctx->recordingFailed.store(true, std::memory_order_release);
        inputs.fail();
        return mcdr::abi::failWith(operation, message);
    };
    const int declaration = inputs.beginPreparedBatch();
    if (declaration < 0) return reject(vanilla::lastFailureText());
    if (declaration == 0) {
        if (const auto applied = applyGraphicsInputReads(ctx); !applied) return reject(applied.error().message);
    }
    if (const auto recorded = recordIndexedDrawBatch(ctx, batch); !recorded)
        return reject(recorded.error().message);
    if (inputs.finish() != 1) return reject(vanilla::lastFailureText());
    return 1;
}

int32_t MCDR_CALL mcdr_dx12DrawIndexedBatchV2(
    mcdr_command_ctx* ctx, uintptr_t* batchHandle, const mcdr_indexed_draw_v1* draws, int32_t drawCount,
    int32_t vertexStride, const mcdr_binding_slot* sharedBindings, int32_t bindingCount,
    const int32_t* constantSlots, int32_t constantCount, const mcdr_constant_buffer_range_v1* constants) {
    constexpr auto operation = "mcdr_dx12DrawIndexedBatchV2";
    if (!ctx || !batchHandle || drawCount < 0 || (drawCount == 0 ? vertexStride < 0 : vertexStride <= 0) || bindingCount < 0 ||
        bindingCount > D3D12_MAX_ROOT_COST || constantCount < 0 || constantCount > bindingCount)
        return mcdr::abi::failWith(operation, "Invalid batch configuration");
    PersistentIndexedBatch candidate;
    PersistentIndexedBatch* cached = nullptr;
    const uintptr_t requestedHandle = *batchHandle;
    const auto contextTag = static_cast<uintptr_t>(ctx->deviceGeneration & 0xffffffffu);
    if (requestedHandle != 0 && (requestedHandle >> 32) != contextTag)
        return mcdr::abi::failWith(operation, "Batch handle belongs to another command context");
    if (requestedHandle != 0) {
        const auto found = ctx->persistentIndexedBatches.find(requestedHandle);
        if (found == ctx->persistentIndexedBatches.end())
            return mcdr::abi::failWith(operation, "Unknown or released batch handle");
        cached = &found->second;
        if (cached->deviceGeneration != ctx->deviceGeneration)
            return mcdr::abi::failWith(operation, "Batch handle belongs to another device generation");
        if (drawCount != 0 || constantCount != 0 || draws || constantSlots || constants)
            return mcdr::abi::failWith(operation, "Batch cache hits cannot provide row arrays");
        if (!cached->draws.empty() && (bindingCount != 0 && !sharedBindings))
            return mcdr::abi::failWith(operation, "Missing shared bindings");
    } else {
        if (drawCount == 0 || !draws || (bindingCount != 0 && !sharedBindings) ||
            (constantCount != 0 && (!constantSlots || !constants)))
            return mcdr::abi::failWith(operation, "Missing batch array");
        const auto drawSize = static_cast<size_t>(drawCount);
        const auto constantSize = static_cast<size_t>(constantCount);
        constexpr auto maximumBytes = std::numeric_limits<size_t>::max();
        if (drawSize > maximumBytes / sizeof(*draws) ||
            (constantSize && drawSize > maximumBytes / sizeof(*constants) / constantSize))
            return mcdr::abi::failWith(operation, "Batch array size overflow");
        candidate.deviceGeneration = ctx->deviceGeneration;
        candidate.draws.assign(draws, draws + drawSize);
        if (constantSize != 0) candidate.constantSlots.assign(constantSlots, constantSlots + constantSize);
        if (constantSize != 0) candidate.constants.assign(constants, constants + drawSize * constantSize);
        candidate.vertexStride = static_cast<UINT>(vertexStride);
        cached = &candidate;
    }
    const auto currentDraws = requestedHandle == 0 ? std::span<const mcdr_indexed_draw_v1>{cached->draws}
                                                    : std::span<const mcdr_indexed_draw_v1>{cached->draws};
    const auto currentConstants = std::span<const mcdr_constant_buffer_range_v1>{cached->constants};
    IndexedDrawBatch batch{currentDraws, cached->constantSlots, currentConstants, cached->vertexStride};
    batch.sharedIndexBuffer = cached->sharedIndexBuffer;
    batch.writesDepth = cached->writesDepth;
    if (requestedHandle != 0 && cached->orderedArguments) {
        batch.persistent = true;
        batch.persistentArguments = std::static_pointer_cast<CommandContext::OrderedIndexedArguments>(
            cached->orderedArguments);
    }
    if (requestedHandle == 0) {
        if (const auto prepared = prepareIndexedDrawBatch(ctx, batch, sharedBindings,
                static_cast<UINT>(bindingCount)); !prepared)
            return mcdr::abi::failWith(operation, prepared.error().message);
        candidate.pipelineGeneration = ctx->currentPipeline->shaderGeneration;
        candidate.rootSignature = ctx->currentPipeline->rootSignature;
        candidate.sharedIndexBuffer = batch.sharedIndexBuffer;
        candidate.writesDepth = batch.writesDepth;
        const auto appendFixedRead = [&](Dx12Object* object, uint32_t state) {
            candidate.fixedReads.push_back({object, 0, 1,
                isUploadHeap(object->heapType) ? static_cast<uint32_t>(D3D12_RESOURCE_STATE_GENERIC_READ) : state});
        };
        for (size_t slot = 1; slot < ctx->currentPipeline->vertexStrides.size(); ++slot) {
            if (ctx->currentPipeline->vertexStrides[slot] != 0) {
                appendFixedRead(ctx->graphicsVertexBuffers[slot], D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
            }
        }
        for (const auto& draw : candidate.draws) {
            appendFixedRead(draw.vertexBuffer, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
            appendFixedRead(draw.indexBuffer, D3D12_RESOURCE_STATE_INDEX_BUFFER);
        }
        for (const auto& constant : candidate.constants) {
            appendFixedRead(constant.buffer, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        }
        candidate.objectLeases.reserve(candidate.fixedReads.size());
        for (const auto& range : candidate.fixedReads)
            candidate.objectLeases.push_back(retainObjectLease(range.object));
    } else {
        if (const auto prepared = preparePersistentIndexedDrawBatch(ctx, *cached, batch, sharedBindings,
                static_cast<UINT>(bindingCount)); !prepared)
            return mcdr::abi::failWith(operation, prepared.error().message);
        frame_calls::record(FrameCall::PersistentBatchHits);
    }
    RasterInputScope inputs(ctx);
    const auto reject = [&](const std::string& message) {
        ctx->recordingFailed.store(true, std::memory_order_release);
        inputs.fail();
        return mcdr::abi::failWith(operation, message);
    };
    const int declaration = inputs.beginPreparedBatch();
    if (declaration < 0) return reject(vanilla::lastFailureText());
    if (declaration == 0) {
        if (const auto applied = applyGraphicsInputReads(ctx); !applied) return reject(applied.error().message);
    }
    if (const auto recorded = recordIndexedDrawBatch(ctx, batch); !recorded)
        return reject(recorded.error().message);
    if (inputs.finish() != 1) return reject(vanilla::lastFailureText());
    if (requestedHandle == 0) {
        if (ctx->orderedIndexedBatchRecorded &&
            ctx->lastOrderedIndexedArguments < ctx->orderedIndexedArguments.size()) {
            candidate.orderedArguments = ctx->orderedIndexedArguments[ctx->lastOrderedIndexedArguments];
            frame_calls::record(FrameCall::PersistentBatchUploadedBytes,
                batch.draws.size() * sizeof(CommandContext::OrderedIndexedArgument));
        }
        frame_calls::record(FrameCall::PersistentBatchValidatedRows, batch.draws.size());
        uintptr_t next = (contextTag << 32) | (ctx->nextPersistentIndexedBatch++ & 0xffffffffu);
        if ((next & 0xffffffffu) == 0 || ctx->nextPersistentIndexedBatch > 0xffffffffu ||
            ctx->persistentIndexedBatches.contains(next))
            return mcdr::abi::failWith(operation, "Persistent batch handle space exhausted");
        ctx->persistentIndexedBatches.emplace(next, std::move(candidate));
        *batchHandle = next;
        frame_calls::record(FrameCall::PersistentBatchMisses);
    }
    return 1;
}

int32_t MCDR_CALL mcdr_dx12ReleaseIndexedDrawBatchV2(mcdr_command_ctx* ctx, uintptr_t batchHandle) {
    constexpr auto operation = "mcdr_dx12ReleaseIndexedDrawBatchV2";
    if (!ctx || batchHandle == 0) return mcdr::abi::failWith(operation, "Invalid batch handle");
    if ((batchHandle >> 32) != static_cast<uintptr_t>(ctx->deviceGeneration & 0xffffffffu))
        return mcdr::abi::failWith(operation, "Batch handle belongs to another command context");
    if (ctx->persistentIndexedBatches.erase(batchHandle) != 1)
        return mcdr::abi::failWith(operation, "Unknown or released batch handle");
    return 1;
}

int32_t MCDR_CALL mcdr_dx12MultiDrawIndexedSeparate(mcdr_command_ctx* ctx, const int32_t* firstIndices,
                                                    const int32_t* indexCounts, const int32_t* baseVertices,
                                                    int32_t instanceCount, int32_t firstInstance,
                                                    int32_t drawCount) {
    if (drawCount < 0 || (drawCount > 0 && (firstIndices == nullptr || indexCounts == nullptr
                                            || baseVertices == nullptr))) {
        return mcdr::abi::failWith("mcdr_dx12MultiDrawIndexedSeparate", "invalid draw array");
    }
    if (drawCount == 0) return 1;
    return recordRasterInputs("mcdr_dx12MultiDrawIndexedSeparate", ctx, true, nullptr,
                              [&]() -> mcdr::Result<void> {
                                  for (int32_t drawIndex = 0; drawIndex < drawCount; ++drawIndex) {
                                      if (auto result = drawIndexedInstanced(
                                          ctx, static_cast<UINT>(indexCounts[drawIndex]),
                                          static_cast<UINT>(instanceCount), firstIndices[drawIndex],
                                          baseVertices[drawIndex], static_cast<UINT>(firstInstance)); !result)
                                          return result;
                                  }
                                  return {};
                              });
}

int32_t MCDR_CALL mcdr_dx12MultiDrawPacked(mcdr_command_ctx* ctx, const int32_t* drawParameters,
                                           int32_t instanceCount, int32_t firstInstance,
                                           int32_t drawCount) {
    if (drawCount < 0 || (drawCount > 0 && drawParameters == nullptr)) {
        return mcdr::abi::failWith("mcdr_dx12MultiDrawPacked", "invalid draw array");
    }
    if (drawCount == 0) return 1;
    return recordRasterInputs("mcdr_dx12MultiDrawPacked", ctx, false, nullptr, [&]() -> mcdr::Result<void> {
        for (int32_t drawIndex = 0; drawIndex < drawCount; ++drawIndex) {
            const int32_t* draw = drawParameters + static_cast<size_t>(drawIndex) * 2;
            if (auto result = drawInstanced(ctx, static_cast<UINT>(draw[1]),
                                            static_cast<UINT>(instanceCount), static_cast<UINT>(draw[0]),
                                            static_cast<UINT>(firstInstance)); !result)
                return result;
        }
        return {};
    });
}

int32_t MCDR_CALL mcdr_dx12MultiDrawSeparate(mcdr_command_ctx* ctx, const int32_t* firstVertices,
                                             const int32_t* vertexCounts, int32_t drawCount) {
    if (drawCount < 0 || (drawCount > 0 && (firstVertices == nullptr || vertexCounts == nullptr))) {
        return mcdr::abi::failWith("mcdr_dx12MultiDrawSeparate", "invalid draw array");
    }
    if (drawCount == 0) return 1;
    return recordRasterInputs("mcdr_dx12MultiDrawSeparate", ctx, false, nullptr, [&]() -> mcdr::Result<void> {
        for (int32_t drawIndex = 0; drawIndex < drawCount; ++drawIndex) {
            if (auto result = drawInstanced(ctx, static_cast<UINT>(vertexCounts[drawIndex]), 1,
                                            static_cast<UINT>(firstVertices[drawIndex]), 0); !result)
                return result;
        }
        return {};
    });
}

int32_t MCDR_CALL mcdr_dx12DrawIndexedIndirect(mcdr_command_ctx* ctx, mcdr_object* commands, int64_t offset,
                                               int32_t drawCount) {
    return recordRasterInputs("mcdr_dx12DrawIndexedIndirect", ctx, true, commands, [&] {
        return drawIndexedIndirect(ctx, commands, offset, static_cast<UINT>(drawCount));
    });
}

int32_t MCDR_CALL mcdr_dx12DrawTerrainIndirectV1(mcdr_command_ctx* ctx, mcdr_object* commands, int64_t offset,
                                                 int64_t countOffset, int32_t maxCount) {
    constexpr auto operation = "mcdr_dx12DrawTerrainIndirectV1";
    if (maxCount < 0) return mcdr::abi::failWith(operation, "Terrain draw count is negative");
    if (maxCount == 0) return 1;
    return recordRasterInputs(operation, ctx, true, commands, [&] {
        return drawTerrainIndirect(ctx, commands, offset, countOffset, static_cast<UINT>(maxCount));
    }, RasterReads::Required);
}

int32_t MCDR_CALL mcdr_dx12DrawIndirect(mcdr_command_ctx* ctx, mcdr_object* commands, int64_t offset,
                                        int32_t drawCount) {
    return recordRasterInputs("mcdr_dx12DrawIndirect", ctx, false, commands, [&] {
        return drawIndirect(ctx, commands, offset, static_cast<UINT>(drawCount));
    });
}

}
