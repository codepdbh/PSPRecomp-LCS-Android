#version 450
#include "post_common.glsl"
#include "fsr1.glsl"
// FSR 1 sharpening (RCAS), at the window's resolution.
void main() {
    ivec2 ip = ivec2(gl_FragCoord.xy);
    vec3 e = load(ip);
    color = vec4(FsrRcas(load(ip + ivec2(0, -1)), load(ip + ivec2(-1, 0)), e,
                         load(ip + ivec2(1, 0)), load(ip + ivec2(0, 1)), post.target_size.z), 1.0);
}
