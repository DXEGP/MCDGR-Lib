struct VS_OUT { float4 pos : SV_Position; float2 tc : TEXCOORD0; };
VS_OUT main(float2 pos : POSITION, float2 tc : TEXCOORD0) {
    VS_OUT o;
    o.pos = float4(pos, 0.0f, 1.0f);
    o.tc = tc;
    return o;
}

