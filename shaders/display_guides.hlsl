
struct Layer {
    column_major float4x4 inverseRaster;
    column_major float4x4 sourceToCommon;
    uint2 extent;
    uint flags;
    uint composition;
    float2 jitter;
    float2 padding;
};
cbuffer DisplayConstants : register(b0) {
    Layer world;
    Layer viewmodel;
    column_major float4x4 canonicalProjection;
    column_major float4x4 inverseCurrentPost;
    column_major float4x4 previousPost;
    uint2 displayExtent;
    uint layerCount;
    uint dilate;
};
Texture2D<float> worldDepth : register(t0);
Texture2D<float2> worldMotion : register(t1);
Texture2D<float> viewmodelDepth : register(t2);
Texture2D<float4> viewmodelMotion : register(t3);
Texture2D<float4> worldCoverage : register(t4);
Texture2D<float4> sourceTuples : register(t5);
RWTexture2D<float4> mergedTuples : register(u0);
RWTexture2D<float> finalDepth : register(u1);
RWTexture2D<float2> finalMotion : register(u2);
RWByteAddressBuffer guideValidity : register(u3);

struct DisplayRecord {
    uint3 grid : SV_DispatchGrid;
    uint stage;
};

float2 mapUv(column_major float4x4 transform, float2 uv) {
    float4 mappedPoint = mul(transform, float4(uv, 0.0, 1.0));
    return mappedPoint.xy / mappedPoint.w;
}

float canonicalDepth(Layer layer, uint2 coordinate, float depth, out bool valid) {
    valid = isfinite(depth) && depth >= 0.0 && depth <= 1.0;
    if (!valid || depth == 0.0) return 0.0;
    float2 uv = (float2(coordinate) + 0.5) / float2(layer.extent);
    float4 eye = mul(layer.inverseRaster, float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0));
    if (!all(isfinite(eye)) || abs(eye.w) <= 1e-7) { valid = false; return 0.0; }
    eye /= eye.w;
    float4 common = mul(layer.sourceToCommon, eye);
    float4 encoded = mul(canonicalProjection, common);
    if (!all(isfinite(encoded)) || encoded.w <= 1e-7) { valid = false; return 0.0; }
    float result = encoded.z / encoded.w;
    valid = isfinite(result) && result >= -1e-5 && result <= 1.00001;
    return valid ? saturate(result) : 0.0;
}

float4 sourceTuple(uint kind, Layer layer, float2 unwarpedUv, float2 currentFinal) {
    float2 samplePosition = unwarpedUv * float2(layer.extent) + layer.jitter - 0.5;
    int2 first = int2(floor(samplePosition));
    float4 selected = 0.0;
    float bestDistance = 1e30;
    [unroll]
    for (int index = 0; index < 4; ++index) {
        int2 coordinate = clamp(first + int2(index & 1, index >> 1), int2(0, 0), int2(layer.extent) - 1);
        float depth = kind == 1u ? worldDepth.Load(int3(coordinate, 0)) : viewmodelDepth.Load(int3(coordinate, 0));
        float coverageSample = kind == 1u ? ((layer.flags & 8u) != 0u ? worldCoverage.Load(int3(coordinate, 0)).x
            : 3.0 / 255.0) : sourceTuples.Load(int3(coordinate, 0)).x;
        if (!isfinite(coverageSample) || coverageSample < 0.0 || coverageSample > 1.0) {
            guideValidity.InterlockedOr(0, 2u);
            continue;
        }
        uint coverage = uint(round(coverageSample * 255.0));
        if (coverage != 0u && coverage != 1u && coverage != 3u) {
            guideValidity.InterlockedOr(0, 2u);
            continue;
        }
        if ((coverage & 1u) == 0u) continue;
        bool depthValid;
        float encoded = canonicalDepth(layer, uint2(coordinate), depth, depthValid);
        float distance = dot(float2(coordinate) - samplePosition, float2(coordinate) - samplePosition);
        if (encoded < selected.z || (encoded == selected.z && distance >= bestDistance)) continue;
        float2 motion = kind == 1u ? worldMotion.Load(int3(coordinate, 0))
            : viewmodelMotion.Load(int3(coordinate, 0)).xy;
        bool motionValid = depthValid && (layer.flags & 3u) == 3u && all(isfinite(motion));
        bool hasHistory = (coverage & 2u) != 0u;
        float2 previousUv = unwarpedUv + motion / float2(layer.extent);
        float2 previousFinal = mapUv(previousPost, previousUv);
        float2 displayMotion = (previousFinal - currentFinal) * float2(displayExtent);
        motionValid = motionValid && all(isfinite(displayMotion)) && all(abs(displayMotion) <= 65504.0);
        uint provenance = kind | ((layer.flags & 4u) != 0u ? 4u : 0u) |
            (motionValid ? (hasHistory ? 8u : 16u) : 0u);
        selected = float4(motionValid ? displayMotion : float2(0.0, 0.0), encoded, (float)provenance);
        bestDistance = distance;
    }
    return selected;
}

[Shader("node")]
[NodeLaunch("broadcasting")]
[NodeIsProgramEntry]
[NodeMaxDispatchGrid(2048, 2048, 1)]
[NumThreads(8, 8, 1)]
void DisplayGuides(DispatchNodeInputRecord<DisplayRecord> input, uint3 threadId : SV_DispatchThreadID) {
    uint2 pixel = threadId.xy;
    if (any(pixel >= displayExtent)) return;
    if (input.Get().stage == 0u) {
        float2 finalUv = (float2(pixel) + 0.5) / float2(displayExtent);
        float2 sourceUv = mapUv(inverseCurrentPost, finalUv);
        float4 selected = sourceTuple(1u, world, sourceUv, finalUv);
        if (layerCount > 1u) {
            float4 hand = sourceTuple(2u, viewmodel, sourceUv, finalUv);
            if (hand.w > 0.0 && (viewmodel.composition == 1u || hand.z > selected.z)) selected = hand;
        }
        mergedTuples[pixel] = selected;
        return;
    }
    float4 selected = sourceTuples.Load(int3(pixel, 0));
    bool reconstruct = (uint(selected.w) & 16u) != 0u;
    if (dilate != 0u || reconstruct) {
        float bestDistance = 1e30;
        float4 nearest = selected;
        [unroll]
        for (int index = 0; index < 9; ++index) {
            int2 coordinate = clamp(int2(pixel) + int2(index % 3 - 1, index / 3 - 1),
                int2(0, 0), int2(displayExtent) - 1);
            float4 candidate = sourceTuples.Load(int3(coordinate, 0));
            if (dilate != 0u && candidate.z > selected.z) {
                selected = candidate;
                bestDistance = 1e30;
            }
            if ((uint(selected.w) & 16u) != 0u && (uint(candidate.w) & 11u) == ((uint(selected.w) & 3u) | 8u)) {
                float distance = abs(candidate.z - selected.z);
                if (distance < bestDistance) {
                    bestDistance = distance;
                    nearest = candidate;
                }
            }
        }
        if (bestDistance <= max(selected.z * 0.02, 1e-6)) selected.xy = nearest.xy;
    }
    finalDepth[pixel] = selected.z;
    bool motionValid = (uint(selected.w) & 24u) != 0u;
    if (!motionValid) guideValidity.InterlockedOr(0, 1u);
    finalMotion[pixel] = motionValid ? selected.xy : float2(0.0, 0.0);
}

