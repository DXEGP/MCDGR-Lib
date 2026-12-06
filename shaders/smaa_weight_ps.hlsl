struct VS_OUT { float4 pos : SV_Position; float2 tc : TEXCOORD0; };
Texture2D<float2> edgesTex : register(t0, space0);
SamplerState smaaSampler : register(s0, space0);
static const int kMaxSearch = 8;
float4 main(VS_OUT IN) : SV_Target {
    uint w, h; edgesTex.GetDimensions(w, h);
    float2 texel = float2(1.0f / (float)w, 1.0f / (float)h);
    float2 e = edgesTex.SampleLevel(smaaSampler, IN.tc, 0).rg;
    float wx = 0.0f, wy = 0.0f;
    if (e.r > 0.5f) {
        int up = 0, down = 0;
        for (int k = 1; k <= kMaxSearch; ++k) {
            float2 n = edgesTex.SampleLevel(smaaSampler, IN.tc - float2(0.0f, texel.y * k), 0).rg;
            if (n.r < 0.5f) { up = (n.g > 0.5f) ? k : 0; break; }
        }
        for (int k = 1; k <= kMaxSearch; ++k) {
            float2 n = edgesTex.SampleLevel(smaaSampler, IN.tc + float2(0.0f, texel.y * k), 0).rg;
            if (n.r < 0.5f) { down = (n.g > 0.5f) ? k : 0; break; }
        }
        int near = (up == 0) ? down : ((down == 0) ? up : min(up, down));
        if (near > 0) wx = saturate(0.5f / (float)near);
    }
    if (e.g > 0.5f) {
        int left = 0, right = 0;
        for (int k = 1; k <= kMaxSearch; ++k) {
            float2 n = edgesTex.SampleLevel(smaaSampler, IN.tc - float2(texel.x * k, 0.0f), 0).rg;
            if (n.g < 0.5f) { left = (n.r > 0.5f) ? k : 0; break; }
        }
        for (int k = 1; k <= kMaxSearch; ++k) {
            float2 n = edgesTex.SampleLevel(smaaSampler, IN.tc + float2(texel.x * k, 0.0f), 0).rg;
            if (n.g < 0.5f) { right = (n.r > 0.5f) ? k : 0; break; }
        }
        int near = (left == 0) ? right : ((right == 0) ? left : min(left, right));
        if (near > 0) wy = saturate(0.5f / (float)near);
    }
    return float4(wx, wy, 0.0f, 1.0f);
}

