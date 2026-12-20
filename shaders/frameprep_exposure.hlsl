
Texture2D<float4> sourceColor : register(t0);
RWStructuredBuffer<float2> tileOutput : register(u0);
StructuredBuffer<float2> tileInput : register(t1);
RWTexture2D<float> exposureOutput : register(u1);
cbuffer ExposureConstants : register(b0) {
    uint width; uint height; uint tilesX; uint tileCount;
    uint colorEncoding; float preExposure;
};
groupshared float2 reduction[256];
float linearChannel(float value) {
    return value <= 0.04045 ? value / 12.92 : pow((value + 0.055) / 1.055, 2.4);
}
[numthreads(16, 16, 1)]
void MeterTiles(uint3 pixel : SV_DispatchThreadID, uint3 group : SV_GroupID,
    uint local : SV_GroupIndex) {
    float2 sampleValue = 0.0;
    if (pixel.x < width && pixel.y < height) {
        float3 color = sourceColor.Load(int3(pixel.xy, 0)).rgb;
        color = all(isfinite(color)) ? max(color, 0.0) : 0.0;
        if ((colorEncoding & 1u) != 0) color = float3(linearChannel(color.r), linearChannel(color.g), linearChannel(color.b));
        float luminance = dot(color / preExposure, float3(0.2126, 0.7152, 0.0722));
        sampleValue = float2(log2(clamp(luminance, 0.000001, 65504.0)), 1.0);
    }
    reduction[local] = sampleValue;
    GroupMemoryBarrierWithGroupSync();
    for (uint stride = 128; stride > 0; stride >>= 1) {
        if (local < stride) reduction[local] += reduction[local + stride];
        GroupMemoryBarrierWithGroupSync();
    }
    if (local == 0) tileOutput[group.y * tilesX + group.x] = reduction[0];
}
[numthreads(256, 1, 1)]
void ReduceExposure(uint local : SV_GroupIndex) {
    if ((colorEncoding & 2u) != 0) {
        if (local == 0) exposureOutput[uint2(0, 0)] = 1.0;
        return;
    }
    float2 total = 0.0;
    for (uint index = local; index < tileCount; index += 256) total += tileInput[index];
    reduction[local] = total;
    GroupMemoryBarrierWithGroupSync();
    for (uint stride = 128; stride > 0; stride >>= 1) {
        if (local < stride) reduction[local] += reduction[local + stride];
        GroupMemoryBarrierWithGroupSync();
    }
    if (local == 0) exposureOutput[uint2(0, 0)] = clamp(0.18 * exp2(-reduction[0].x / max(reduction[0].y, 1.0)), 0.0001, 10000.0);
}

