struct VS_OUT { float4 pos : SV_Position; float2 tc : TEXCOORD0; };
Texture2D<float4> srcTex : register(t0, space0);
SamplerState smaaSampler : register(s0, space0);
static const float kThreshold = 0.10f;
static const float3 kLumaW = float3(0.2126f, 0.7152f, 0.0722f);
float SmaaLuma(float3 c) { return dot(c, kLumaW); }
float4 main(VS_OUT IN) : SV_Target {
    uint w, h; srcTex.GetDimensions(w, h);
    float2 texel = float2(1.0f / (float)w, 1.0f / (float)h);
    float lc = SmaaLuma(srcTex.SampleLevel(smaaSampler, IN.tc, 0).rgb);
    float ll = SmaaLuma(srcTex.SampleLevel(smaaSampler, IN.tc - float2(texel.x, 0.0f), 0).rgb);
    float lt = SmaaLuma(srcTex.SampleLevel(smaaSampler, IN.tc - float2(0.0f, texel.y), 0).rgb);
    float2 e = step(kThreshold, float2(abs(lc - ll), abs(lc - lt)));
    return float4(e, 0.0f, 0.0f);
}

