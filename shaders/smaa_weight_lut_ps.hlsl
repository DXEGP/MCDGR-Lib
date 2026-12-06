struct VS_OUT { float4 pos : SV_Position; float2 tc : TEXCOORD0; };
Texture2D<float2> edgesTex : register(t0, space0);
Texture2D<float2> areaTex  : register(t1, space0);
Texture2D<float>  searchTex: register(t2, space0);
SamplerState smaaSampler    : register(s0, space0);
SamplerState smaaLutSampler : register(s1, space0);
#define SMAA_THRESHOLD 0.10
#define SMAA_MAX_SEARCH_STEPS 16
#define SMAA_MAX_SEARCH_STEPS_DIAG 8
#define SMAA_CORNER_ROUNDING 25
#define SMAA_CORNER_ROUNDING_NORM 0.25
#define SMAA_AREATEX_MAX_DISTANCE 16
#define SMAA_AREATEX_MAX_DISTANCE_DIAG 20
#define SMAA_AREATEX_SUBTEX_SIZE (1.0 / 7.0)
#define SMAA_SEARCHTEX_SIZE float2(66.0, 33.0)
#define SMAA_SEARCHTEX_PACKED_SIZE float2(64.0, 16.0)
#define SMAASampleLevelZero(tex, coord) tex.SampleLevel(smaaLutSampler, coord, 0)
#define SMAASampleLevelZeroOffset(tex, coord, offset) tex.SampleLevel(smaaLutSampler, coord, 0, offset)
float2 SMAADecodeDiagBilinearAccess(float2 e) {
    e.r = e.r * abs(5.0 * e.r - 5.0 * 0.75);
    return round(e);
}
float4 SMAADecodeDiagBilinearAccess(float4 e) {
    e.rb = e.rb * abs(5.0 * e.rb - 5.0 * 0.75);
    return round(e);
}
void SMAAMovc(bool2 cond, inout float2 variable, float2 value) {
    if (cond.x) variable.x = value.x;
    if (cond.y) variable.y = value.y;
}
float2 SMAASearchDiag1(float2 rt, float2 texcoord, float2 dir, out float2 e) {
    float4 coord = float4(texcoord, -1.0, 1.0);
    float3 t = float3(rt.xy, 1.0);
    for (;;) {
        if (!(coord.z < (float)(SMAA_MAX_SEARCH_STEPS_DIAG - 1) && coord.w > 0.9)) break;
        coord.xyz = mad(t, float3(dir, 1.0), coord.xyz);
        e = SMAASampleLevelZero(edgesTex, coord.xy).rg;
        coord.w = dot(e, float2(0.5, 0.5));
    }
    return coord.zw;
}
float2 SMAASearchDiag2(float2 rt, float2 texcoord, float2 dir, out float2 e) {
    float4 coord = float4(texcoord, -1.0, 1.0);
    coord.x += 0.25 * rt.x;
    float3 t = float3(rt.xy, 1.0);
    for (;;) {
        if (!(coord.z < (float)(SMAA_MAX_SEARCH_STEPS_DIAG - 1) && coord.w > 0.9)) break;
        coord.xyz = mad(t, float3(dir, 1.0), coord.xyz);
        e = SMAASampleLevelZero(edgesTex, coord.xy).rg;
        e = SMAADecodeDiagBilinearAccess(e);
        coord.w = dot(e, float2(0.5, 0.5));
    }
    return coord.zw;
}
float2 SMAAAreaDiag(float2 areaTexel, float2 dist, float2 e, float offset) {
    float2 texcoord = mad(float2(SMAA_AREATEX_MAX_DISTANCE_DIAG, SMAA_AREATEX_MAX_DISTANCE_DIAG), e, dist);
    texcoord = mad(areaTexel, texcoord, 0.5 * areaTexel);
    texcoord.x += 0.5;
    texcoord.y += SMAA_AREATEX_SUBTEX_SIZE * offset;
    return SMAASampleLevelZero(areaTex, texcoord).rg;
}
float2 SMAACalculateDiagWeights(float2 rt, float2 areaTexel, float2 texcoord, float2 e, float4 subsampleIndices) {
    float2 weights = float2(0.0, 0.0);
    float4 d;
    float2 end;
    if (e.r > 0.0) {
        d.xz = SMAASearchDiag1(rt, texcoord, float2(-1.0, 1.0), end);
        d.x += (float)(end.y > 0.9);
    } else {
        d.xz = float2(0.0, 0.0);
    }
    d.yw = SMAASearchDiag1(rt, texcoord, float2(1.0, -1.0), end);
    [branch]
    if (d.x + d.y > 2.0) {
        float4 coords = mad(float4(-d.x + 0.25, d.x, d.y, -d.y - 0.25), rt.xyxy, texcoord.xyxy);
        float4 c;
        c.xy = SMAASampleLevelZeroOffset(edgesTex, coords.xy, int2(-1, 0)).rg;
        c.zw = SMAASampleLevelZeroOffset(edgesTex, coords.zw, int2(1, 0)).rg;
        c.yxwz = SMAADecodeDiagBilinearAccess(c.xyzw);
        float2 cc = mad(float2(2.0, 2.0), c.xz, c.yw);
        SMAAMovc(bool2(step(0.9, d.zw)), cc, float2(0.0, 0.0));
        weights += SMAAAreaDiag(areaTexel, d.xy, cc, subsampleIndices.z);
    }
    d.xz = SMAASearchDiag2(rt, texcoord, float2(-1.0, -1.0), end);
    if (SMAASampleLevelZeroOffset(edgesTex, texcoord, int2(1, 0)).r > 0.0) {
        d.yw = SMAASearchDiag2(rt, texcoord, float2(1.0, 1.0), end);
        d.y += (float)(end.y > 0.9);
    } else {
        d.yw = float2(0.0, 0.0);
    }
    [branch]
    if (d.x + d.y > 2.0) {
        float4 coords = mad(float4(-d.x, -d.x, d.y, d.y), rt.xyxy, texcoord.xyxy);
        float4 c;
        c.x = SMAASampleLevelZeroOffset(edgesTex, coords.xy, int2(-1, 0)).g;
        c.y = SMAASampleLevelZeroOffset(edgesTex, coords.xy, int2(0, -1)).r;
        c.zw = SMAASampleLevelZeroOffset(edgesTex, coords.zw, int2(1, 0)).gr;
        float2 cc = mad(float2(2.0, 2.0), c.xz, c.yw);
        SMAAMovc(bool2(step(0.9, d.zw)), cc, float2(0.0, 0.0));
        weights += SMAAAreaDiag(areaTexel, d.xy, cc, subsampleIndices.w).gr;
    }
    return weights;
}
float SMAASearchLength(float2 searchTexel, float2 e, float offset) {
    float2 scale = SMAA_SEARCHTEX_SIZE * float2(0.5, -1.0);
    float2 bias = SMAA_SEARCHTEX_SIZE * float2(offset, 1.0);
    scale += float2(-1.0, 1.0);
    bias += float2(0.5, -0.5);
    scale *= searchTexel;
    bias *= searchTexel;
    return SMAASampleLevelZero(searchTex, mad(scale, e, bias)).r;
}
float SMAASearchXLeft(float2 rt, float2 searchTexel, float2 texcoord, float end) {
    float2 e = float2(0.0, 1.0);
    for (;;) {
        if (!(texcoord.x > end && e.g > 0.8281 && e.r == 0.0)) break;
        e = SMAASampleLevelZero(edgesTex, texcoord).rg;
        texcoord = mad(-float2(2.0, 0.0), rt.xy, texcoord);
    }
    float offset = mad(-(255.0 / 127.0), SMAASearchLength(searchTexel, e, 0.0), 3.25);
    return mad(rt.x, offset, texcoord.x);
}
float SMAASearchXRight(float2 rt, float2 searchTexel, float2 texcoord, float end) {
    float2 e = float2(0.0, 1.0);
    for (;;) {
        if (!(texcoord.x < end && e.g > 0.8281 && e.r == 0.0)) break;
        e = SMAASampleLevelZero(edgesTex, texcoord).rg;
        texcoord = mad(float2(2.0, 0.0), rt.xy, texcoord);
    }
    float offset = mad(-(255.0 / 127.0), SMAASearchLength(searchTexel, e, 0.5), 3.25);
    return mad(-rt.x, offset, texcoord.x);
}
float SMAASearchYUp(float2 rt, float2 searchTexel, float2 texcoord, float end) {
    float2 e = float2(1.0, 0.0);
    for (;;) {
        if (!(texcoord.y > end && e.r > 0.8281 && e.g == 0.0)) break;
        e = SMAASampleLevelZero(edgesTex, texcoord).rg;
        texcoord = mad(-float2(0.0, 2.0), rt.xy, texcoord);
    }
    float offset = mad(-(255.0 / 127.0), SMAASearchLength(searchTexel, e.gr, 0.0), 3.25);
    return mad(rt.y, offset, texcoord.y);
}
float SMAASearchYDown(float2 rt, float2 searchTexel, float2 texcoord, float end) {
    float2 e = float2(1.0, 0.0);
    for (;;) {
        if (!(texcoord.y < end && e.r > 0.8281 && e.g == 0.0)) break;
        e = SMAASampleLevelZero(edgesTex, texcoord).rg;
        texcoord = mad(float2(0.0, 2.0), rt.xy, texcoord);
    }
    float offset = mad(-(255.0 / 127.0), SMAASearchLength(searchTexel, e.gr, 0.5), 3.25);
    return mad(-rt.y, offset, texcoord.y);
}
float2 SMAAArea(float2 areaTexel, float2 dist, float e1, float e2, float offset) {
    float2 texcoord = mad(float2(SMAA_AREATEX_MAX_DISTANCE, SMAA_AREATEX_MAX_DISTANCE),
                          round(4.0 * float2(e1, e2)), dist);
    texcoord = mad(areaTexel, texcoord, 0.5 * areaTexel);
    texcoord.y = mad(SMAA_AREATEX_SUBTEX_SIZE, offset, texcoord.y);
    return SMAASampleLevelZero(areaTex, texcoord).rg;
}
void SMAADetectHorizontalCornerPattern(inout float2 weights, float4 texcoord, float2 d) {
    float2 leftRight = step(d.xy, d.yx);
    float2 rounding = (1.0 - SMAA_CORNER_ROUNDING_NORM) * leftRight;
    rounding /= leftRight.x + leftRight.y;
    float2 factor = float2(1.0, 1.0);
    factor.x -= rounding.x * SMAASampleLevelZeroOffset(edgesTex, texcoord.xy, int2(0, 1)).r;
    factor.x -= rounding.y * SMAASampleLevelZeroOffset(edgesTex, texcoord.zw, int2(1, 1)).r;
    factor.y -= rounding.x * SMAASampleLevelZeroOffset(edgesTex, texcoord.xy, int2(0, -2)).r;
    factor.y -= rounding.y * SMAASampleLevelZeroOffset(edgesTex, texcoord.zw, int2(1, -2)).r;
    weights *= saturate(factor);
}
void SMAADetectVerticalCornerPattern(inout float2 weights, float4 texcoord, float2 d) {
    float2 leftRight = step(d.xy, d.yx);
    float2 rounding = (1.0 - SMAA_CORNER_ROUNDING_NORM) * leftRight;
    rounding /= leftRight.x + leftRight.y;
    float2 factor = float2(1.0, 1.0);
    factor.x -= rounding.x * SMAASampleLevelZeroOffset(edgesTex, texcoord.xy, int2(1, 0)).g;
    factor.x -= rounding.y * SMAASampleLevelZeroOffset(edgesTex, texcoord.zw, int2(1, 1)).g;
    factor.y -= rounding.x * SMAASampleLevelZeroOffset(edgesTex, texcoord.xy, int2(-2, 0)).g;
    factor.y -= rounding.y * SMAASampleLevelZeroOffset(edgesTex, texcoord.zw, int2(-2, 1)).g;
    weights *= saturate(factor);
}
float4 main(VS_OUT IN) : SV_Target {
    uint w, h; edgesTex.GetDimensions(w, h);
    float2 texelSize = float2(1.0 / (float)w, 1.0 / (float)h);
    float4 rt = float4(texelSize.x, texelSize.y, 1.0 / texelSize.x, 1.0 / texelSize.y);
    uint aw, ah; areaTex.GetDimensions(aw, ah);
    float2 areaTexel = float2(1.0 / (float)aw, 1.0 / (float)ah);
    uint sw, sh; searchTex.GetDimensions(sw, sh);
    float2 searchTexel = float2(1.0 / (float)sw, 1.0 / (float)sh);
    float2 pixcoord = IN.tc * float2((float)w, (float)h);
    float4 offset[3];
    offset[0] = mad(texelSize.xyxy, float4(-0.25, -0.125, 0.25, -0.125), IN.tc.xyxy);
    offset[1] = mad(texelSize.xyxy, float4(-0.125, -0.25, -0.125, 0.25), IN.tc.xyxy);
    offset[2] = mad(texelSize.xyxy, float4(-2.0, -2.0, 2.0, 2.0), IN.tc.xyxy);
    float4 subsampleIndices = float4(0.0, 0.0, 0.0, 0.0);
    float4 weights = float4(0.0, 0.0, 0.0, 0.0);
    float2 e = edgesTex.SampleLevel(smaaSampler, IN.tc, 0).rg;
    [branch]
    if (e.g > 0.0) {
        weights.rg = SMAACalculateDiagWeights(rt.xy, areaTexel, IN.tc, e, subsampleIndices);
        [branch]
        if (weights.r == -weights.g) {
            float2 d;
            float3 coords;
            coords.x = SMAASearchXLeft(rt.xy, areaTexel, offset[0].xy, offset[2].x);
            coords.y = offset[1].y;
            d.x = coords.x;
            float e1 = SMAASampleLevelZero(edgesTex, coords.xy).r;
            coords.z = SMAASearchXRight(rt.xy, areaTexel, offset[0].zw, offset[2].y);
            d.y = coords.z;
            d = abs(round(mad(rt.zz, d, -pixcoord.xx)));
            float2 sqrt_d = sqrt(d);
            float e2 = SMAASampleLevelZeroOffset(edgesTex, coords.zy, int2(1, 0)).r;
            weights.rg = SMAAArea(areaTexel, sqrt_d, e1, e2, subsampleIndices.y);
            coords.y = IN.tc.y;
            SMAADetectHorizontalCornerPattern(weights.rg, coords.xyzy, d);
        } else {
            e.r = 0.0;
        }
    }
    [branch]
    if (e.r > 0.0) {
        float2 d;
        float3 coords;
        coords.y = SMAASearchYUp(rt.xy, areaTexel, offset[1].xy, offset[2].z);
        coords.x = offset[0].x;
        d.x = coords.y;
        float e1 = SMAASampleLevelZero(edgesTex, coords.xy).g;
        coords.z = SMAASearchYDown(rt.xy, areaTexel, offset[1].zw, offset[2].w);
        d.y = coords.z;
        d = abs(round(mad(rt.ww, d, -pixcoord.yy)));
        float2 sqrt_d = sqrt(d);
        float e2 = SMAASampleLevelZeroOffset(edgesTex, coords.xz, int2(0, 1)).g;
        weights.ba = SMAAArea(areaTexel, sqrt_d, e1, e2, subsampleIndices.x);
        coords.x = IN.tc.x;
        SMAADetectVerticalCornerPattern(weights.ba, coords.xyxz, d);
    }
    return weights;
}

