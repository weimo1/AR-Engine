// Shared GPU-Driven static scene instance and 128B material layouts (std430).
struct StaticInstance {
    mat4 modelMatrix;
    vec4 normalColumn0;
    vec4 normalColumn1;
    vec4 normalColumn2;
    vec4 boundsMin;
    vec4 boundsMax;
    uint firstIndex;
    uint indexCount;
    int vertexOffset;
    uint materialIndex;
};

struct StaticMaterial {
    vec4 baseColorFactor;              // offset 0
    vec4 emissiveFactorAndNormalScale; // offset 16 (xyz = linear emissive, w = normalScale)
    vec4 metallicRoughnessAoCutoff;    // offset 32 (x = metallic, y = roughness, z = aoStrength, w = alphaCutoff)
    vec4 uvScaleOffset;                // offset 48 (xy = scale, zw = offset)
    uvec4 textureSlots0;               // offset 64 (x = baseColor, y = metalRough, z = normal, w = emissive)
    uvec4 textureSlots1;               // offset 80 (x = occlusion, yzw = 0)
    uvec4 flagsAndMeta;                // offset 96 (x = flags, y = alphaMode, z = materialId, w = 0)
    uvec4 reserved;                    // offset 112 (zero)
};
