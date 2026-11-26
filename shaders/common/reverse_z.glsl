// Shared Reverse-Z view-space position reconstruction (RH/ZO, negative viewport height).
vec3 reconstructViewPositionReverseZ(
    vec2 fragCoord, vec2 targetSize, float depth, mat4 inverseProjection)
{
    vec2 ndc = 2.0 * fragCoord / targetSize - 1.0;
    vec4 viewPosition = inverseProjection * vec4(ndc.x, -ndc.y, depth, 1.0);
    return viewPosition.xyz / viewPosition.w;
}
