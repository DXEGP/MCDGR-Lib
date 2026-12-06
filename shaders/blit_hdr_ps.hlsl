struct VS_OUT { float4 pos : SV_Position; float2 tc : TEXCOORD0; };
Texture2D<float4> srcTex : register(t0, space0);
SamplerState blitSampler : register(s0, space0);
cbuffer BlitHdrParams : register(b0, space0) {
    float sdrWhiteScale;  // SDR white (nits) / 80
    float hdrEnabled;     // 0 = pass-through, 1 = sRGB->linear
    float2 hdrPadding;
};
float3 srgbToLinear(float3 c) {
    return (c <= 0.04045f) ? (c / 12.92f) : pow((c + 0.055f) / 1.055f, 2.4f);
}
float4 main(VS_OUT IN) : SV_Target {
    float4 c = srcTex.Sample(blitSampler, IN.tc);
    // hdrEnabled=0：float 链但没开 HDR（或色彩空间被拒）→ 原样直通，与 SDR 等价。
    if (hdrEnabled < 0.5f) return c;
    return float4(srgbToLinear(c.rgb) * sdrWhiteScale, c.a);
}

