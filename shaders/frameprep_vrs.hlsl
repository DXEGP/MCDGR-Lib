
Texture2D<float> depthInput : register(t0);
Texture2D<float2> motionInput : register(t1);
Texture2D<uint> previousInput : register(t2);
RWTexture2D<uint> vrsOutput : register(u0);
RWTexture2D<uint> candidateOutput : register(u1);

struct VrsEntryRecord {
    uint3 grid : SV_DispatchGrid;
    uint width;
    uint height;
    uint tileSize;
    uint edgePermille;
    uint motionPixels;
    uint flags;
    float previousToCurrent[16];
    float currentToPrevious[16];
};

float4 transformClip(float coefficients[16], float4 clipPoint) {
    return float4(coefficients[0], coefficients[1], coefficients[2], coefficients[3]) * clipPoint.x +
        float4(coefficients[4], coefficients[5], coefficients[6], coefficients[7]) * clipPoint.y +
        float4(coefficients[8], coefficients[9], coefficients[10], coefficients[11]) * clipPoint.z +
        float4(coefficients[12], coefficients[13], coefficients[14], coefficients[15]) * clipPoint.w;
}

bool projectUv(float4 clip, out float2 uv, out float depth) {
    uv = 0.0;
    depth = 0.0;
    if (!all(isfinite(clip)) || clip.w <= 0.0) return false;
    float3 ndc = clip.xyz / clip.w;
    uv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
    depth = ndc.z;
    return all(isfinite(ndc)) && depth >= 0.0 && depth <= 1.0 &&
        all(uv >= 0.0) && all(uv <= 1.0);
}

bool depthFootprint(VrsEntryRecord entry, float2 uv, out float depth, out int2 base) {
    depth = 0.0;
    base = int2(0, 0);
    float2 pixel = uv * float2(entry.width, entry.height) - 0.5;
    if (!all(isfinite(pixel)) || any(pixel < 0.0) ||
        any(pixel >= float2(entry.width - 1u, entry.height - 1u))) return false;
    base = int2(floor(pixel));
    float4 depths = float4(depthInput.Load(int3(base, 0)),
        depthInput.Load(int3(base + int2(1, 0), 0)),
        depthInput.Load(int3(base + int2(0, 1), 0)),
        depthInput.Load(int3(base + int2(1, 1), 0)));
    if (!all(isfinite(depths)) || any(depths <= 1.0e-5) || any(depths >= 0.99999)) return false;
    float minimum = min(min(depths.x, depths.y), min(depths.z, depths.w));
    float maximum = max(max(depths.x, depths.y), max(depths.z, depths.w));
    if ((maximum - minimum) / max(minimum, 1.0e-4) > (float)entry.edgePermille * 0.001) return false;
    float2 fraction = frac(pixel);
    depth = lerp(lerp(depths.x, depths.y, fraction.x), lerp(depths.z, depths.w, fraction.x), fraction.y);
    return true;
}

bool reprojectSample(VrsEntryRecord entry, float2 targetUv, out float currentDepth, out bool priorCoarse) {
    currentDepth = 0.0;
    priorCoarse = false;
    if (any(targetUv < 0.0) || any(targetUv > 1.0)) return false;
    float2 targetNdc = float2(targetUv.x * 2.0 - 1.0, 1.0 - targetUv.y * 2.0);
    float4 initial = transformClip(entry.currentToPrevious, float4(targetNdc, 0.0, 1.0));
    if (!all(isfinite(initial)) || initial.w <= 0.0) return false;
    float2 sourceUv = float2(initial.x / initial.w * 0.5 + 0.5, 0.5 - initial.y / initial.w * 0.5);
    int2 footprint = int2(0, 0);
    bool converged = false;
    [loop]
    for (uint iteration = 0u; iteration < 4u; ++iteration) {
        float sourceDepth;
        if (!depthFootprint(entry, sourceUv, sourceDepth, footprint)) return false;
        float2 sourceNdc = float2(sourceUv.x * 2.0 - 1.0, 1.0 - sourceUv.y * 2.0);
        float2 projectedUv;
        if (!projectUv(transformClip(entry.previousToCurrent, float4(sourceNdc, sourceDepth, 1.0)),
            projectedUv, currentDepth)) return false;
        float2 residual = targetUv - projectedUv;
        if (length(residual * float2(entry.width, entry.height)) <= 0.75) {
            converged = true;
            break;
        }
        sourceUv += residual;
    }
    if (!converged) return false;
    priorCoarse = (entry.flags & 8u) != 0u;
    [unroll]
    for (uint corner = 0u; corner < 4u; ++corner) {
        int2 sourcePixel = footprint + int2(corner & 1u, corner >> 1u);
        if ((entry.flags & 4u) != 0u) {
            float2 motion = motionInput.Load(int3(sourcePixel, 0));
            if (!all(isfinite(motion)) || any(abs(motion) > (float)entry.motionPixels)) return false;
        }
        if ((entry.flags & 8u) != 0u) {
            uint2 previousTile = uint2(sourcePixel) / entry.tileSize;
            priorCoarse = priorCoarse && previousInput.Load(int3(previousTile, 0)) == 5u;
        }
    }
    return true;
}

[Shader("node")]
[NodeLaunch("broadcasting")]
[NodeIsProgramEntry]
[NodeMaxDispatchGrid(65535, 1, 1)]
[NumThreads(64, 1, 1)]
void VrsClassify(DispatchNodeInputRecord<VrsEntryRecord> input,
    uint dispatchThread : SV_DispatchThreadID) {
    VrsEntryRecord entry = input.Get();
    uint tilesX = (entry.width + entry.tileSize - 1u) / entry.tileSize;
    uint tilesY = (entry.height + entry.tileSize - 1u) / entry.tileSize;
    uint tileCount = tilesX * tilesY;
    if (dispatchThread >= tileCount) return;
    uint2 tile = uint2(dispatchThread % tilesX, dispatchThread / tilesX);
    uint2 origin = tile * entry.tileSize;
    uint2 end = min(uint2(entry.width - 1u, entry.height - 1u),
                    origin + uint2(entry.tileSize - 1u, entry.tileSize - 1u));
    bool candidateCoarse = false;
    bool priorCoarse = (entry.flags & 8u) != 0u;
    if ((entry.flags & 1u) != 0u) {
        candidateCoarse = true;
        float minimumDepth = 1.0;
        float maximumDepth = 0.0;
        [loop]
        for (uint sampleIndex = 0u; sampleIndex < 9u; ++sampleIndex) {
            float2 fraction = float2(sampleIndex % 3u, sampleIndex / 3u) * 0.5;
            float2 targetPixel = lerp(float2(origin) - 0.5, float2(end) + 1.5, fraction);
            float currentDepth;
            bool samplePriorCoarse;
            if (!reprojectSample(entry, targetPixel / float2(entry.width, entry.height),
                currentDepth, samplePriorCoarse)) {
                candidateCoarse = false;
                break;
            }
            minimumDepth = min(minimumDepth, currentDepth);
            maximumDepth = max(maximumDepth, currentDepth);
            priorCoarse = priorCoarse && samplePriorCoarse;
        }
        candidateCoarse = candidateCoarse && (maximumDepth - minimumDepth) / max(minimumDepth, 1.0e-4) <=
            (float)entry.edgePermille * 0.001;
    }
    candidateOutput[tile] = candidateCoarse ? 5u : 0u;
    vrsOutput[tile] = candidateCoarse && ((entry.flags & 2u) == 0u || priorCoarse) ? 5u : 0u;
}

