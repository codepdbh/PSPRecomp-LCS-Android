#version 450
#include "post_common.glsl"
// FXAA after mudlord's (2013, WTFPL), the version PPSSPP and Dolphin ship.
#define FXAA_REDUCE_MIN (1.0 / 128.0)
#define FXAA_REDUCE_MUL (1.0 / 8.0)
#define FXAA_SPAN_MAX 8.0

vec3 at(vec2 p) { return texture(source, p).rgb; }

void main() {
    vec2 inverse_vp = post.source_size.zw;
    vec2 frag = uv * post.source_size.xy;
    vec3 rgbNW = at((frag + vec2(-1.0, -1.0)) * inverse_vp);
    vec3 rgbNE = at((frag + vec2(1.0, -1.0)) * inverse_vp);
    vec3 rgbSW = at((frag + vec2(-1.0, 1.0)) * inverse_vp);
    vec3 rgbSE = at((frag + vec2(1.0, 1.0)) * inverse_vp);
    vec3 rgbM = at(frag * inverse_vp);
    const vec3 luma = vec3(0.299, 0.587, 0.114);
    float lumaNW = dot(rgbNW, luma);
    float lumaNE = dot(rgbNE, luma);
    float lumaSW = dot(rgbSW, luma);
    float lumaSE = dot(rgbSE, luma);
    float lumaM = dot(rgbM, luma);
    float lumaMin = min(lumaM, min(min(lumaNW, lumaNE), min(lumaSW, lumaSE)));
    float lumaMax = max(lumaM, max(max(lumaNW, lumaNE), max(lumaSW, lumaSE)));

    vec2 dir;
    dir.x = -((lumaNW + lumaNE) - (lumaSW + lumaSE));
    dir.y = ((lumaNW + lumaSW) - (lumaNE + lumaSE));
    float dirReduce = max((lumaNW + lumaNE + lumaSW + lumaSE) * (0.25 * FXAA_REDUCE_MUL), FXAA_REDUCE_MIN);
    float rcpDirMin = 1.0 / (min(abs(dir.x), abs(dir.y)) + dirReduce);
    dir = min(vec2(FXAA_SPAN_MAX), max(vec2(-FXAA_SPAN_MAX), dir * rcpDirMin)) * inverse_vp;

    vec2 p = frag * inverse_vp;
    vec3 rgbA = 0.5 * (at(p + dir * (1.0 / 3.0 - 0.5)) + at(p + dir * (2.0 / 3.0 - 0.5)));
    vec3 rgbB = rgbA * 0.5 + 0.25 * (at(p + dir * -0.5) + at(p + dir * 0.5));
    float lumaB = dot(rgbB, luma);
    color = vec4((lumaB < lumaMin || lumaB > lumaMax) ? rgbA : rgbB, 1.0);
}
