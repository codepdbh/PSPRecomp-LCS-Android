#version 450
#include "post_common.glsl"
#include "fsr1.glsl"
// FSR 1 upscaling (EASU) of the rendered frame to the window.
void main() {
    vec2 pp = uv * post.source_size.xy - 0.5;
    if (post.source_size.x >= post.target_size.x * 0.99)
        color = vec4(load(ivec2(floor(pp + 0.5))), 1.0);   // nothing to upscale
    else
        color = vec4(FsrEasu(pp), 1.0);
}
