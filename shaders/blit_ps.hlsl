struct VS_OUT { float4 pos : SV_Position; float2 tc : TEXCOORD0; };
MCDR_DRAW_SRV(srcTex, 0, 0, Texture2D<float4>)
MCDR_DRAW_SAMPLER(blitSampler, 0, 0, SamplerState)
float4 main(VS_OUT IN) : SV_Target {
    return srcTex.Sample(blitSampler, IN.tc);
}

