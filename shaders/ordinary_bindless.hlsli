struct MCDRMaterialRecord {
    uint4 srvIndices[16];
    uint4 samplerIndices[16];
    uint4 metadata;
};

cbuffer MCDRMaterialTable : register(b0, space2) {
    MCDRMaterialRecord MCDRMaterials[120];
};
cbuffer MCDRMaterialSelection : register(b1, space2) {
    uint MCDRMaterialIndex;
};
#define MCDR_DRAW_SRV(Name, Row, Component, ...) \
    static const __VA_ARGS__ Name = ResourceDescriptorHeap[MCDRMaterials[MCDRMaterialIndex].srvIndices[Row][Component]];

#define MCDR_DRAW_SAMPLER(Name, Row, Component, ...) \
    static const __VA_ARGS__ Name = SamplerDescriptorHeap[MCDRMaterials[MCDRMaterialIndex].samplerIndices[Row][Component]];

