// Shared by the post-processing fragment shaders.
layout(set = 0, binding = 0) uniform sampler2D source;
layout(push_constant) uniform Post {
    vec4 source_size;   // width, height, 1/width, 1/height
    vec4 target_size;   // width, height, RCAS sharpness (linear), unused
} post;
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;

vec3 load(ivec2 p) {
    return texelFetch(source, clamp(p, ivec2(0), ivec2(post.source_size.xy) - 1), 0).rgb;
}
