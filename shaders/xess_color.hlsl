
Texture2D<float4> sourceColor : register(t0);
cbuffer Conversion : register(b0) { uint operation; };
struct VertexOutput { float4 position : SV_Position; };
VertexOutput ColorVertex(uint vertex : SV_VertexID) {
    VertexOutput result;
    result.position = float4(vertex == 2 ? 3.0 : -1.0, vertex == 1 ? 3.0 : -1.0, 0.0, 1.0);
    return result;
}
float decodeChannel(float value) {
    return value <= 0.04045 ? value / 12.92 : pow((value + 0.055) / 1.055, 2.4);
}
float encodeChannel(float value) {
    return value <= 0.0031308 ? value * 12.92 : 1.055 * pow(value, 1.0 / 2.4) - 0.055;
}
float4 ColorPixel(VertexOutput input) : SV_Target0 {
    float4 color = sourceColor.Load(int3(uint2(input.position.xy), 0));
    color = all(isfinite(color)) ? color : 0.0;
    color.rgb = max(color.rgb, 0.0);
    if (operation == 1) color.rgb = float3(decodeChannel(color.r), decodeChannel(color.g), decodeChannel(color.b));
    if (operation == 2) color.rgb = float3(encodeChannel(color.r), encodeChannel(color.g), encodeChannel(color.b));
    return color;
}

