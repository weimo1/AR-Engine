// Shared world-space Y-axis rotation for Skybox and IBL environment sampling.
vec3 rotateWorldY(vec3 dir, float radians)
{
    float c = cos(radians);
    float s = sin(radians);
    // Rotating the environment by +radians around +Y queries the unrotated cubemap by -radians.
    return vec3(dir.x * c - dir.z * s, dir.y, dir.x * s + dir.z * c);
}
