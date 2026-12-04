#version 460
layout(std140, binding=0) uniform Params {
    vec4 destination; vec4 source; vec4 row0; vec4 row1; vec4 row2;
    vec4 bias; vec4 color; ivec4 options; vec4 chromaScaleOffset;
    vec4 gamut0; vec4 gamut1; vec4 gamut2; vec4 hdr;
} p;
layout(location=0) out vec2 uv;
layout(location=1) out vec2 chromaUV;
void main() {
    const vec2 corners[6] = vec2[6](vec2(0,0),vec2(1,0),vec2(0,1),
                                   vec2(0,1),vec2(1,0),vec2(1,1));
    vec2 q = corners[gl_VertexID];
    vec2 position = p.destination.xy + q * p.destination.zw;
    gl_Position = vec4(position.x*2.0-1.0, 1.0-position.y*2.0, 0, 1);
    if (p.options.z == 90) q = vec2(q.y, 1.0-q.x);
    else if (p.options.z == 180) q = 1.0-q;
    else if (p.options.z == 270) q = vec2(1.0-q.y, q.x);
    uv = p.source.xy + q * p.source.zw;
    // The pinned fragment compiler loses one coordinate component when this
    // multiply/add feeds chroma texture instructions. Interpolate a separate
    // varying so both chroma axes survive for planar and interleaved formats.
    chromaUV = uv * p.chromaScaleOffset.xy + p.chromaScaleOffset.zw;
}
