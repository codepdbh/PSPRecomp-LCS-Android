#version 450
#include "post_common.glsl"
// Bilinear scaling to the window.
void main() { color = vec4(texture(source, uv).rgb, 1.0); }
