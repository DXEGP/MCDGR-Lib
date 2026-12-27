Texture2D<float4> sourceMip : register(t0);
SamplerState linearClamp : register(s0);

float4 vertexMain(uint vertexIndex : SV_VertexID) : SV_Position
{
    const float2 corner = float2((vertexIndex << 1) & 2, vertexIndex & 2);
    return float4(corner * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}

float4 pixelMain(float4 position : SV_Position) : SV_Target
{
    uint2 sourceSize;
    sourceMip.GetDimensions(sourceSize.x, sourceSize.y);
    const uint2 targetSize = max(sourceSize / 2, 1);
    if (all((sourceSize == targetSize * 2) | (sourceSize == 1)))
        return sourceMip.SampleLevel(linearClamp, position.xy / float2(targetSize), 0.0);

    const uint2 pixel = uint2(position.xy);
    const uint2 lower = pixel * sourceSize;
    const uint2 upper = lower + sourceSize;
    const uint2 begin = lower / targetSize;
    const uint2 end = (upper + targetSize - 1) / targetSize;
    float4 sum = 0.0;
    for (uint row = begin.y; row < end.y; ++row) {
        const uint weightY = min(upper.y, (row + 1) * targetSize.y) - max(lower.y, row * targetSize.y);
        for (uint column = begin.x; column < end.x; ++column) {
            const uint weightX = min(upper.x, (column + 1) * targetSize.x) - max(lower.x, column * targetSize.x);
            sum += sourceMip.Load(int3(column, row, 0)) * float(weightX * weightY);
        }
    }
    return sum / float(sourceSize.x * sourceSize.y);
}
