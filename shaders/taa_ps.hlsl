struct VS_OUT { float4 pos : SV_Position; float2 tc : TEXCOORD0; };
cbuffer Params : register(b0, space0) {
    float2 ScreenSize;
    float2 RcpScreenSize;
    float Blend;
    float ResetHistory;
    float2 Jitter;
    float2 PrevJitter;
    float2 ParamsPad;
};
Texture2D<float4> Scene : register(t1, space0);
Texture2D<float4> HistoryBuffer : register(t2, space0);
Texture2D<float2> Motion : register(t3, space0);
float3 toYCoCg(float3 c) {
    return float3(dot(c, float3(0.25, 0.5, 0.25)), dot(c, float3(0.5, 0.0, -0.5)),
                  dot(c, float3(-0.25, 0.5, -0.25)));
}
float3 fromYCoCg(float3 y) {
    float t = y.x - y.z;
    return float3(t + y.y, y.x + y.z, t - y.y);
}
float3 fetchScene(int2 coord, int2 maxCoord) {
    return Scene.Load(int3(clamp(coord, int2(0, 0), maxCoord), 0)).rgb;
}
float3 fetchHistory(int2 coord, int2 maxCoord) {
    return HistoryBuffer.Load(int3(clamp(coord, int2(0, 0), maxCoord), 0)).rgb;
}
float3 bilinearScene(float2 uv, int2 maxCoord) {
    float2 texel = uv * ScreenSize - 0.5;
    int2 baseCoord = int2(floor(texel));
    float2 f = texel - float2(baseCoord);
    float3 c00 = fetchScene(baseCoord, maxCoord);
    float3 c10 = fetchScene(baseCoord + int2(1, 0), maxCoord);
    float3 c01 = fetchScene(baseCoord + int2(0, 1), maxCoord);
    float3 c11 = fetchScene(baseCoord + int2(1, 1), maxCoord);
    return lerp(lerp(c00, c10, f.x), lerp(c01, c11, f.x), f.y);
}
float3 bilinearHistory(float2 uv, int2 maxCoord) {
    float2 texel = uv * ScreenSize - 0.5;
    int2 baseCoord = int2(floor(texel));
    float2 f = texel - float2(baseCoord);
    float3 c00 = fetchHistory(baseCoord, maxCoord);
    float3 c10 = fetchHistory(baseCoord + int2(1, 0), maxCoord);
    float3 c01 = fetchHistory(baseCoord + int2(0, 1), maxCoord);
    float3 c11 = fetchHistory(baseCoord + int2(1, 1), maxCoord);
    return lerp(lerp(c00, c10, f.x), lerp(c01, c11, f.x), f.y);
}
float4 main(VS_OUT IN) : SV_Target0 {
    int2 size = int2(ScreenSize + 0.5);
    int2 maxCoord = size - 1;
    int2 coord = clamp(int2(IN.pos.xy), int2(0, 0), maxCoord);
    // 累加网格不抖动：本帧颜色按 jitter 的反方向重采样回未抖动网格，历史只按真实运动
    // 矢量取样。jitter 注入的是投影矩阵列 2，内容在 NDC 里往 +2j/尺寸 走；换算成像素
    // 坐标（y 向下）就是内容整体移动 (+J.x, -J.y) ⇒ 要取回 I(c) 得采样 c - (+J.x, -J.y)。
    float2 curUv = (float2(coord) + 0.5 - float2(Jitter.x, -Jitter.y)) * RcpScreenSize;
    float3 currentRgb = bilinearScene(curUv, maxCoord);
    float currentA = Scene.Load(int3(coord, 0)).a;
    // 被拒绝的像素用像素中心的原始样本：重采样在不连续处会按亚像素比例混合前景/背景，
    // 这个比例每帧随 Jitter 变却不随场景移动 ⇒ 边缘看起来不跟随摄像机。
    float3 rawRgb = Scene.Load(int3(coord, 0)).rgb;
    // 运动矢量约定 prevPos - curPos（像素单位，真实运动、不含 jitter）。
    float2 mv = Motion.Load(int3(coord, 0)).xy;
    float2 historyUv = (float2(coord) + 0.5 + mv) * RcpScreenSize;
    // 3x3 邻域的 YCoCg 统计（variance clipping 的包围盒）。邻域样本必须和 currentRgb
    // 处在同一个域（未抖动网格），否则包围盒本身逐帧随 Jitter 抖。
    float3 sum = 0.0;
    float3 sumSq = 0.0;
    [unroll] for (int dy = -1; dy <= 1; ++dy) {
        [unroll] for (int dx = -1; dx <= 1; ++dx) {
            float3 y = toYCoCg(bilinearScene(curUv + float2(dx, dy) * RcpScreenSize, maxCoord));
            sum += y;
            sumSq += y * y;
        }
    }
    const float samples = 9.0;
    float3 mean = sum / samples;
    float3 variance = max(sumSq / samples - mean * mean, 0.0);
    float3 lo = mean - 1.5 * sqrt(variance);
    float3 hi = mean + 1.5 * sqrt(variance);
    float3 history = bilinearHistory(historyUv, maxCoord);
    // variance clipping 只钳不拒，权重恒为 1 - Blend：按「钳掉多少」调制权重会让静态边缘
    // 逐帧跳，用户看到的就是「静止也有随机抖动」。
    float3 clamped = clamp(toYCoCg(history), lo, hi);
    float3 resolved = lerp(fromYCoCg(clamped), currentRgb, Blend);
    float motionLength = length(mv);
    bool outside = (historyUv.x < 0.0) || (historyUv.y < 0.0) || (historyUv.x > 1.0) ||
                   (historyUv.y > 1.0);
    bool absurd = !(motionLength <= 0.25 * max(ScreenSize.x, ScreenSize.y));
    if (ResetHistory > 0.5 || outside || absurd) {
        resolved = rawRgb;
    }
    return float4(resolved, currentA);
}

