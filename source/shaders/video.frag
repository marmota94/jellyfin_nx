#version 460
layout(binding=0) uniform sampler2D luma;
layout(binding=1) uniform sampler2D chroma;
layout(binding=2) uniform sampler2D chromaV;
layout(std140, binding=0) uniform Params {
    vec4 destination; vec4 source; vec4 row0; vec4 row1; vec4 row2;
    vec4 bias; vec4 color; ivec4 options; vec4 chromaScaleOffset;
    vec4 gamut0; vec4 gamut1; vec4 gamut2; vec4 hdr;
} p;
layout(location=0) in vec2 uv;
layout(location=1) in vec2 chromaUV;
layout(location=0) out vec4 result;
// Static HDR to SDR: 203 nit diffuse white, extended Reinhard highlight rolloff.
vec3 hdrToSdr(vec3 rgb) {
    rgb = clamp(rgb, 0.0, 1.0);
    vec3 linear;
    if (p.hdr.x < 1.5) {
        vec3 e = pow(rgb, vec3(1.0/78.84375));
        linear = 10000.0 * pow(max(e-vec3(0.8359375),vec3(0.0)) /
            max(vec3(18.8515625)-18.6875*e,vec3(0.000001)),vec3(1.0/0.1593017578125));
    } else {
        // ARIB B67 inverse OETF followed by the nominal 1000-nit display OOTF.
        linear = mix(rgb*rgb/3.0,(exp((rgb-vec3(0.55991073))/0.17883277)+vec3(0.28466892))/12.0,
            greaterThan(rgb,vec3(0.5)));
        float sceneY = max(dot(linear,vec3(0.2627,0.6780,0.0593)),0.0);
        linear *= 1000.0 * pow(sceneY,0.2);
    }
    linear = max(vec3(dot(p.gamut0.xyz,linear),dot(p.gamut1.xyz,linear),dot(p.gamut2.xyz,linear)),vec3(0.0))/203.0;
    float y = dot(linear,vec3(0.2126,0.7152,0.0722));
    float peak = max(p.hdr.y/203.0,1.0);
    float mapped = y*(1.0+y/(peak*peak))/(1.0+y);
    linear *= mapped/max(y,0.000001);
    // BT709 output transfer; chroma outside the SDR gamut is clipped.
    return clamp(mix(4.5*linear,1.099*pow(max(linear,vec3(0.0)),vec3(0.45))-vec3(0.099),
        greaterThanEqual(linear,vec3(0.018))),0.0,1.0);
}
void main() {
    // Compile separate planar, NV12/P010, A8 and BGRA paths. Keep the whole
    // YUV vector assembly verified by the toolchain's GPU readback probe.
    vec4 ySample = texture(luma, uv);
#if defined(JF_ASS)
    float coverage = ySample.r * p.color.a;
    result = vec4(p.color.rgb * coverage, coverage);
#elif defined(JF_BGRA)
    result = ySample.bgra;
#else
    vec4 uvSample = texture(chroma, chromaUV);
#if defined(JF_NV12)
    vec3 yuv = vec3(ySample.r, uvSample.r, uvSample.g);
#else
    vec4 vSample = texture(chromaV, chromaUV);
    vec3 yuv = vec3(ySample.r, uvSample.r, vSample.r);
#endif
    yuv = yuv * p.bias.w - p.bias.xyz;
    vec3 rgb = vec3(dot(p.row0.xyz,yuv), dot(p.row1.xyz,yuv), dot(p.row2.xyz,yuv));
    result = vec4(p.hdr.x > 0.5 ? hdrToSdr(rgb) : clamp(rgb,0.0,1.0),1.0);
#endif
}
