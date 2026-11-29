#version 450

layout(location = 0) out vec2 vUv;

void main() {
    // Fullscreen triangle covering NDC [-1, 1] x [-1, 1] with UV [0, 1] x [0, 1].
    const vec2 pos[3] = vec2[3](
        vec2(-1.0, -1.0),
        vec2(3.0, -1.0),
        vec2(-1.0, 3.0)
    );
    const vec2 uvs[3] = vec2[3](
        vec2(0.0, 0.0),
        vec2(2.0, 0.0),
        vec2(0.0, 2.0)
    );
    gl_Position = vec4(pos[gl_VertexIndex], 0.0, 1.0);
    vUv = uvs[gl_VertexIndex];
}
