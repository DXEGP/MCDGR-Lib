cbuffer MCDRDrawIndices : register(b0, space2) {
    uint4 MCDRIndices[16];
};
SamplerState MCDRPointWrap : register(s0);

#define MCDR_DRAW_SRV(Name, Row, Component, ...) \
    static const __VA_ARGS__ Name = ResourceDescriptorHeap[MCDRIndices[Row][Component]];

#define MCDR_DRAW_SAMPLER(Name, ...) \
    static const __VA_ARGS__ Name = MCDRPointWrap;

