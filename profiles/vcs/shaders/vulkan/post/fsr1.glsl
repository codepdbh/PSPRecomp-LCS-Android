// AMD FidelityFX Super Resolution 1.0: EASU and RCAS, ported from ffx_fsr1.h.
//
// Copyright(c) 2021 Advanced Micro Devices, Inc. All rights reserved.
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files(the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions :
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
// THE SOFTWARE.

// Approximations used by the reference so zero inputs stay finite.
float FsrRcpLo(float a) { return uintBitsToFloat(0x7ef07ebbu - floatBitsToUint(a)); }
float FsrRsqLo(float a) { return uintBitsToFloat(0x5f347d74u - (floatBitsToUint(a) >> 1u)); }
float FsrRcpMed(float a) {
    float b = uintBitsToFloat(0x7ef19fffu - floatBitsToUint(a));
    return b * (-b * a + 2.0);
}
float FsrMin3(float a, float b, float c) { return min(a, min(b, c)); }
float FsrMax3(float a, float b, float c) { return max(a, max(b, c)); }
vec3 FsrMin3(vec3 a, vec3 b, vec3 c) { return min(a, min(b, c)); }
vec3 FsrMax3(vec3 a, vec3 b, vec3 c) { return max(a, max(b, c)); }
// Luma times 2.
float FsrLuma(vec3 c) { return c.b * 0.5 + (c.r * 0.5 + c.g); }

void FsrEasuSet(inout vec2 dir, inout float len, float w, float lA, float lB, float lC, float lD, float lE) {
    float dc = lD - lC;
    float cb = lC - lB;
    float lenX = FsrRcpLo(max(abs(dc), abs(cb)));
    float dirX = lD - lB;
    dir.x += dirX * w;
    lenX = clamp(abs(dirX) * lenX, 0.0, 1.0);
    lenX *= lenX;
    len += lenX * w;
    float ec = lE - lC;
    float ca = lC - lA;
    float lenY = FsrRcpLo(max(abs(ec), abs(ca)));
    float dirY = lE - lA;
    dir.y += dirY * w;
    lenY = clamp(abs(dirY) * lenY, 0.0, 1.0);
    lenY *= lenY;
    len += lenY * w;
}

void FsrEasuTap(inout vec3 aC, inout float aW, vec2 off, vec2 dir, vec2 len, float lob, float clp, vec3 c) {
    vec2 v = vec2(off.x * dir.x + off.y * dir.y, off.x * -dir.y + off.y * dir.x);
    v *= len;
    float d2 = min(v.x * v.x + v.y * v.y, clp);
    float wB = (2.0 / 5.0) * d2 - 1.0;
    float wA = lob * d2 - 1.0;
    wB *= wB;
    wA *= wA;
    wB = (25.0 / 16.0) * wB - (25.0 / 16.0 - 1.0);
    float w = wB * wA;
    aC += c * w;
    aW += w;
}

// Edge adaptive upscale at source texel position 'pp' (texel centres at integers).
vec3 FsrEasu(vec2 pp) {
    vec2 fp = floor(pp);
    pp -= fp;
    ivec2 f0 = ivec2(fp);
    vec3 b = load(f0 + ivec2(0, -1));
    vec3 c = load(f0 + ivec2(1, -1));
    vec3 e = load(f0 + ivec2(-1, 0));
    vec3 f = load(f0);
    vec3 g = load(f0 + ivec2(1, 0));
    vec3 h = load(f0 + ivec2(2, 0));
    vec3 i = load(f0 + ivec2(-1, 1));
    vec3 j = load(f0 + ivec2(0, 1));
    vec3 k = load(f0 + ivec2(1, 1));
    vec3 l = load(f0 + ivec2(2, 1));
    vec3 n = load(f0 + ivec2(0, 2));
    vec3 o = load(f0 + ivec2(1, 2));
    float bL = FsrLuma(b), cL = FsrLuma(c);
    float eL = FsrLuma(e), fL = FsrLuma(f), gL = FsrLuma(g), hL = FsrLuma(h);
    float iL = FsrLuma(i), jL = FsrLuma(j), kL = FsrLuma(k), lL = FsrLuma(l);
    float nL = FsrLuma(n), oL = FsrLuma(o);
    vec2 dir = vec2(0.0);
    float len = 0.0;
    FsrEasuSet(dir, len, (1.0 - pp.x) * (1.0 - pp.y), bL, eL, fL, gL, jL);
    FsrEasuSet(dir, len, pp.x * (1.0 - pp.y), cL, fL, gL, hL, kL);
    FsrEasuSet(dir, len, (1.0 - pp.x) * pp.y, fL, iL, jL, kL, nL);
    FsrEasuSet(dir, len, pp.x * pp.y, gL, jL, kL, lL, oL);
    vec2 dir2 = dir * dir;
    float dirR = dir2.x + dir2.y;
    bool zro = dirR < (1.0 / 32768.0);
    dirR = zro ? 1.0 : FsrRsqLo(dirR);
    dir.x = zro ? 1.0 : dir.x;
    dir *= dirR;
    len = len * 0.5;
    len *= len;
    float stretch = (dir.x * dir.x + dir.y * dir.y) * FsrRcpLo(max(abs(dir.x), abs(dir.y)));
    vec2 len2 = vec2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);
    float lob = 0.5 + ((1.0 / 4.0 - 0.04) - 0.5) * len;
    float clp = FsrRcpLo(lob);
    vec3 min4 = min(FsrMin3(f, g, j), k);
    vec3 max4 = max(FsrMax3(f, g, j), k);
    vec3 aC = vec3(0.0);
    float aW = 0.0;
    FsrEasuTap(aC, aW, vec2(0.0, -1.0) - pp, dir, len2, lob, clp, b);
    FsrEasuTap(aC, aW, vec2(1.0, -1.0) - pp, dir, len2, lob, clp, c);
    FsrEasuTap(aC, aW, vec2(-1.0, 1.0) - pp, dir, len2, lob, clp, i);
    FsrEasuTap(aC, aW, vec2(0.0, 1.0) - pp, dir, len2, lob, clp, j);
    FsrEasuTap(aC, aW, vec2(0.0, 0.0) - pp, dir, len2, lob, clp, f);
    FsrEasuTap(aC, aW, vec2(-1.0, 0.0) - pp, dir, len2, lob, clp, e);
    FsrEasuTap(aC, aW, vec2(1.0, 1.0) - pp, dir, len2, lob, clp, k);
    FsrEasuTap(aC, aW, vec2(2.0, 1.0) - pp, dir, len2, lob, clp, l);
    FsrEasuTap(aC, aW, vec2(2.0, 0.0) - pp, dir, len2, lob, clp, h);
    FsrEasuTap(aC, aW, vec2(1.0, 0.0) - pp, dir, len2, lob, clp, g);
    FsrEasuTap(aC, aW, vec2(1.0, 2.0) - pp, dir, len2, lob, clp, o);
    FsrEasuTap(aC, aW, vec2(0.0, 2.0) - pp, dir, len2, lob, clp, n);
    return min(max4, max(min4, aC * (1.0 / aW)));
}

// Robust contrast adaptive sharpening of 'e' from its 4 neighbours.
vec3 FsrRcas(vec3 b, vec3 d, vec3 e, vec3 f, vec3 h, float sharpness) {
    float bL = FsrLuma(b), dL = FsrLuma(d), eL = FsrLuma(e), fL = FsrLuma(f), hL = FsrLuma(h);
    // Noise detection: dithering and grain are not sharpened.
    float nz = 0.25 * bL + 0.25 * dL + 0.25 * fL + 0.25 * hL - eL;
    nz = clamp(abs(nz) * FsrRcpMed(FsrMax3(FsrMax3(bL, dL, eL), fL, hL) -
                                   FsrMin3(FsrMin3(bL, dL, eL), fL, hL)), 0.0, 1.0);
    nz = -0.5 * nz + 1.0;
    vec3 mn4 = min(FsrMin3(b, d, f), h);
    vec3 mx4 = max(FsrMax3(b, d, f), h);
    vec3 hitMin = mn4 / max(4.0 * mx4, vec3(1.0e-5));
    vec3 hitMax = (1.0 - mx4) / min(4.0 * mn4 - 4.0, vec3(-1.0e-5));
    vec3 lobeRGB = max(-hitMin, hitMax);
    float lobe = max(-(0.25 - (1.0 / 16.0)), min(FsrMax3(lobeRGB.r, lobeRGB.g, lobeRGB.b), 0.0)) * sharpness;
    lobe *= nz;
    float rcpL = FsrRcpMed(4.0 * lobe + 1.0);
    return (lobe * b + lobe * d + lobe * h + lobe * f + e) * rcpL;
}
