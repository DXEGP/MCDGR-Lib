struct VS_OUT { float4 pos : SV_Position; float2 tc : TEXCOORD0; };
Texture2D<float4> srcTex : register(t0, space0);
SamplerState sharpenSampler : register(s0, space0);
cbuffer SharpenParams : register(b1, space0) {
    float2 RcpSize;
    float Amount;
    float Pad0;
};
float4 main(VS_OUT IN) : SV_Target {
    float3 c = srcTex.Sample(sharpenSampler, IN.tc).rgb;
    float3 blur = (srcTex.Sample(sharpenSampler, IN.tc + float2( RcpSize.x, 0.0)).rgb
                 + srcTex.Sample(sharpenSampler, IN.tc + float2(-RcpSize.x, 0.0)).rgb
                 + srcTex.Sample(sharpenSampler, IN.tc + float2(0.0,  RcpSize.y)).rgb
                 + srcTex.Sample(sharpenSampler, IN.tc + float2(0.0, -RcpSize.y)).rgb) * 0.25;
    return float4(max(c + (c - blur) * Amount, 0.0), 1.0);
}

