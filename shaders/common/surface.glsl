// Shared world-space PBR surface representation for Deferred, Forward, and OIT shaders.
// Coordinate convention: worldPos, worldNormal, and worldViewDir are ALL in right-handed world space.
#ifndef AR_SHADERS_COMMON_SURFACE_GLSL
#define AR_SHADERS_COMMON_SURFACE_GLSL

struct ArSurface {
    vec3 worldPos;     // World-space surface position
    vec3 worldNormal;  // Unit world-space shading normal (sanitized against worldViewDir)
    vec3 worldViewDir; // Unit world-space vector from surface toward camera
    vec3 baseColor;    // Linear albedo RGB
    float metallic;    // [0, 1]
    float roughness;   // [0, 1]
    vec3 emissive;     // Linear HDR emissive RGB
    float ao;          // Ambient occlusion [0, 1]
    vec3 f0;           // Precomputed Fresnel F0 = mix(vec3(0.04), baseColor, metallic)
    float nv;          // Clamped max(dot(worldNormal, worldViewDir), 1e-4)
};

// Keeps grazing or back-facing normals well-conditioned without producing NaN/Inf in BRDF evaluation.
vec3 arSanitizeSurfaceNormal(vec3 worldNormal, vec3 worldViewDir) {
    float rawNv = dot(worldNormal, worldViewDir);
    if (rawNv < 1e-4) {
        return rawNv <= -0.999 ? worldViewDir
                               : normalize(worldNormal + worldViewDir * (1e-4 - rawNv));
    }
    return worldNormal;
}

ArSurface arMakeSurface(
    vec3 worldPos,
    vec3 unitWorldNormal,
    vec3 unitWorldViewDir,
    vec3 baseColor,
    float metallic,
    float roughness,
    vec3 emissive,
    float ao) {
    ArSurface s;
    s.worldPos = worldPos;
    s.worldViewDir = unitWorldViewDir;
    s.worldNormal = arSanitizeSurfaceNormal(unitWorldNormal, unitWorldViewDir);
    s.baseColor = baseColor;
    s.metallic = clamp(metallic, 0.0, 1.0);
    s.roughness = clamp(roughness, 0.0, 1.0);
    s.emissive = emissive;
    s.ao = clamp(ao, 0.0, 1.0);
    s.f0 = mix(vec3(0.04), s.baseColor, s.metallic);
    s.nv = max(dot(s.worldNormal, s.worldViewDir), 1e-4);
    return s;
}

#endif // AR_SHADERS_COMMON_SURFACE_GLSL
