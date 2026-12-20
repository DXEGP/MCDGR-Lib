struct VS_OUT { float4 pos : SV_Position; float2 tc : TEXCOORD0; };
MCDR_DRAW_SRV(colorTex, 0, 0, Texture2D<float4>)
MCDR_DRAW_SRV(weightsTex, 0, 1, Texture2D<float2>)
MCDR_DRAW_SAMPLER(smaaSampler, 0, 0, SamplerState)
float4 main(VS_OUT IN) : SV_Target {
    uint w, h; weightsTex.GetDimensions(w, h);
    float2 texel = float2(1.0f / (float)w, 1.0f / (float)h);
    float wl = weightsTex.SampleLevel(smaaSampler, IN.tc - float2(texel.x, 0.0f), 0).r;
    float wr = weightsTex.SampleLevel(smaaSampler, IN.tc + float2(texel.x, 0.0f), 0).r;
    float wu = weightsTex.SampleLevel(smaaSampler, IN.tc - float2(0.0f, texel.y), 0).g;
    float wd = weightsTex.SampleLevel(smaaSampler, IN.tc + float2(0.0f, texel.y), 0).g;
    float best = 0.0f;
    float2 dir = float2(0.0f, 0.0f);
    if (wl > best) { best = wl; dir = float2(-1.0f, 0.0f); }
    if (wr > best) { best = wr; dir = float2(1.0f, 0.0f); }
    if (wu > best) { best = wu; dir = float2(0.0f, -1.0f); }
    if (wd > best) { best = wd; dir = float2(0.0f, 1.0f); }
    float3 center = colorTex.SampleLevel(smaaSampler, IN.tc, 0).rgb;
    if (best <= 0.0f) return float4(center, 1.0f);
    float3 blended = colorTex.SampleLevel(smaaSampler, IN.tc + dir * texel * 0.5f, 0).rgb;
    return float4(lerp(center, blended, saturate(best)), 1.0f);
}

