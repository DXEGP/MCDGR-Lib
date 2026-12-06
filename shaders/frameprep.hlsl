
Texture2D<float4> coefficient0 : register(t0);
Texture2D<float4> coefficient1 : register(t1);
Texture2D<float4> frameColor : register(t2);
Texture2D<float> frameDepth : register(t3);
Texture2D<float2> frameMotion : register(t4);
Texture2D<float4> historyColor : register(t5);
Texture2D<float> historyDepth : register(t6);
RWTexture2D<float> maskOutput : register(u0);
RWTexture2D<float> compositionOutput : register(u1);
RWTexture2D<float> responsiveOutput : register(u2);

struct FramePrepEntryRecord {
    uint3 grid : SV_DispatchGrid;
    uint width;
    uint height;
    uint tilesX;
    uint tilesY;
    uint outputFlags;
    uint inputFlags;
    float2 historyJitter;
    column_major float4x4 currentToPrevious;
    uint reserved;
};

struct TileRecord {
    uint3 grid : SV_DispatchGrid;
    uint2 origin;
    uint width;
    uint height;
    uint outputFlags;
    uint inputFlags;
    float2 historyJitter;
    column_major float4x4 currentToPrevious;
    uint reserved;
};

float sampleAbsorbance(float coefficients[8]) {
    float averageAbsorbance = coefficients[0];
    if (averageAbsorbance == 0.0) return 0.0;

    int treeIndexB = 7;
    bool shouldSampleA = treeIndexB >= 1;
    int treeIndexA = treeIndexB - 1;
    treeIndexB += 8;
    treeIndexA += 8;
    float sampleB = averageAbsorbance;
    float sampleA = averageAbsorbance;

    for (int waveletLevel = 0; waveletLevel <= 2; ++waveletLevel) {
        int power = 2 - waveletLevel;
        float waveletWidth = exp2(-(float)power);
        float waveletHeightScale = exp2((float)power * 0.5);
        int parentIndexB = treeIndexB >> 1;
        int isRightHalfB = treeIndexB & 1;
        int waveletSignB = 1 - (isRightHalfB << 1);
        float differenceCoefficientB = coefficients[parentIndexB];
        sampleB -= waveletHeightScale * differenceCoefficientB * waveletSignB;
        treeIndexB = parentIndexB;
        if (shouldSampleA) {
            int parentIndexA = treeIndexA >> 1;
            float differenceCoefficientA = parentIndexA == parentIndexB
                ? differenceCoefficientB : coefficients[parentIndexA];
            int isRightHalfA = treeIndexA & 1;
            int waveletSignA = 1 - (isRightHalfA << 1);
            sampleA -= waveletHeightScale * differenceCoefficientA * waveletSignA;
            treeIndexA = parentIndexA;
        }
    }
    return max(sampleA, 0.0);
}

float3 classification(uint2 pixel, TileRecord tile) {
    float opacity = 0.0;
    if ((tile.inputFlags & 2u) != 0u) {
        float4 firstCoefficients = coefficient0.Load(int3(pixel, 0));
        float4 secondCoefficients = coefficient1.Load(int3(pixel, 0));
        float coefficients[8] = {firstCoefficients.x, firstCoefficients.y, firstCoefficients.z, firstCoefficients.w,
            secondCoefficients.x, secondCoefficients.y, secondCoefficients.z, secondCoefficients.w};
        opacity = saturate(1.0 - clamp(exp(-sampleAbsorbance(coefficients)), 0.0001, 1.0));
    }
    if ((tile.inputFlags & 1u) == 0u) return float3(opacity, 0.0, 0.0);
    float depth = frameDepth.Load(int3(pixel, 0));
    float2 motion = frameMotion.Load(int3(pixel, 0));
    if (!isfinite(depth) || !all(isfinite(motion))) return float3(opacity, 0.0, 1.0);
    float unavailable = depth > 0.0 ? 1.0 : 0.0;
    if ((tile.inputFlags & 4u) == 0u) return float3(opacity, 0.0, unavailable);
    float2 previousPixel = float2(pixel) + motion + tile.historyJitter;
    bool inside = all(previousPixel >= 0.0) && all(previousPixel < float2(tile.width, tile.height));
    if (!inside) return float3(opacity, 0.0, unavailable);
    int2 previous = int2(floor(previousPixel + 0.5));
    previous = clamp(previous, int2(0, 0), int2(tile.width - 1, tile.height - 1));
    float previousDepth = historyDepth.Load(int3(previous, 0));
    float2 uv = (float2(pixel) + 0.5) / float2(tile.width, tile.height);
    float4 projected = mul(tile.currentToPrevious, float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0));
    if (!all(isfinite(projected)) || projected.w <= 0.0) return float3(opacity, 0.0, unavailable);
    float expectedDepth = projected.z / projected.w;
    bool compatible = isfinite(previousDepth) &&
        abs(previousDepth - expectedDepth) <= max(0.0005, abs(expectedDepth) * 0.02);
    if (!compatible) return float3(opacity, 0.0, unavailable);
    float3 currentColor = frameColor.Load(int3(pixel, 0)).rgb;
    float3 previousColor = historyColor.Load(int3(previous, 0)).rgb;
    if (!all(isfinite(currentColor)) || !all(isfinite(previousColor))) return float3(opacity, 0.0, 1.0);
    float3 residual = abs(currentColor - previousColor);
    float scale = max(0.1, max(max(currentColor.r, currentColor.g), currentColor.b));
    float colorChange = saturate((max(max(residual.r, residual.g), residual.b) / scale - 0.05) * 2.0);
    return float3(opacity, colorChange, 0.0);
}

bool occupied(TileRecord tile) {
    [loop]
    for (uint local = 0; local < 64; ++local) {
        uint2 pixel = tile.origin + uint2(local & 7u, local >> 3u);
        if (pixel.x >= tile.width || pixel.y >= tile.height) continue;
        if (any(classification(pixel, tile) > 0.0)) return true;
    }
    return false;
}

[Shader("node")]
[NodeLaunch("broadcasting")]
[NodeIsProgramEntry]
[NodeMaxDispatchGrid(65535, 1, 1)]
[NumThreads(64, 1, 1)]
void TileClassify(DispatchNodeInputRecord<FramePrepEntryRecord> input,
    uint dispatchThread : SV_DispatchThreadID,
    [MaxRecords(64)] [NodeID("TileReconstruct")] NodeOutput<TileRecord> reconstruct,
    [MaxRecordsSharedWith(reconstruct)] [NodeID("TileEmpty")] NodeOutput<TileRecord> empty) {
    FramePrepEntryRecord entry = input.Get();
    uint tileCount = entry.tilesX * entry.tilesY;
    bool valid = dispatchThread < tileCount;
    uint2 tile = valid ? uint2(dispatchThread % entry.tilesX, dispatchThread / entry.tilesX) : 0;
    TileRecord record;
    record.grid = uint3(1u, 1u, 1u);
    record.origin = tile * 8u;
    record.width = entry.width;
    record.height = entry.height;
    record.outputFlags = entry.outputFlags;
    record.inputFlags = entry.inputFlags;
    record.historyJitter = entry.historyJitter;
    record.currentToPrevious = entry.currentToPrevious;
    record.reserved = 0;
    bool hasContent = valid && occupied(record);
    ThreadNodeOutputRecords<TileRecord> reconstructRecords =
        reconstruct.GetThreadNodeOutputRecords(hasContent ? 1 : 0);
    ThreadNodeOutputRecords<TileRecord> emptyRecords =
        empty.GetThreadNodeOutputRecords(valid && !hasContent ? 1 : 0);
    if (hasContent) reconstructRecords.Get() = record;
    if (valid && !hasContent) emptyRecords.Get() = record;
    reconstructRecords.OutputComplete();
    emptyRecords.OutputComplete();
}

[Shader("node")]
[NodeLaunch("broadcasting")]
[NumThreads(64, 1, 1)]
[NodeMaxDispatchGrid(1, 1, 1)]
void TileReconstruct(DispatchNodeInputRecord<TileRecord> input,
    uint local : SV_DispatchThreadID) {
    TileRecord tile = input.Get();
    uint2 p = tile.origin + uint2(local & 7u, local >> 3u);
    if (p.x >= tile.width || p.y >= tile.height) return;
    float3 facts = classification(p, tile);
    if ((tile.outputFlags & 1u) != 0u) maskOutput[p] = max(facts.x * 0.9, facts.y);
    if ((tile.outputFlags & 2u) != 0u) compositionOutput[p] = facts.x;
    if ((tile.outputFlags & 4u) != 0u) responsiveOutput[p] = max(max(facts.x * 0.9, facts.y), facts.z);
}

[Shader("node")]
[NodeLaunch("broadcasting")]
[NumThreads(64, 1, 1)]
[NodeMaxDispatchGrid(1, 1, 1)]
void TileEmpty(DispatchNodeInputRecord<TileRecord> input,
    uint local : SV_DispatchThreadID) {
    TileRecord tile = input.Get();
    uint2 p = tile.origin + uint2(local & 7u, local >> 3u);
    if (p.x < tile.width && p.y < tile.height) {
        if ((tile.outputFlags & 1u) != 0u) maskOutput[p] = 0.0;
        if ((tile.outputFlags & 2u) != 0u) compositionOutput[p] = 0.0;
        if ((tile.outputFlags & 4u) != 0u) responsiveOutput[p] = 0.0;
    }
}

