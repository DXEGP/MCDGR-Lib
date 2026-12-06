struct VS_OUT { float4 pos : SV_Position; float2 tc : TEXCOORD0; };
Texture2D<float4> srcTex : register(t0, space0);
SamplerState blitSampler : register(s0, space0);
float4 main(VS_OUT IN) : SV_Target {
    return srcTex.Sample(blitSampler, IN.tc);
}

