#version 450
/* XboxNX v0.20.21: la profundidad y el stencil como los guarda el Xbox en la
 * RAM (Z en los 24 bits altos, stencil en los 8 bajos), en un destino RGBA8: el
 * rojo es el byte más bajo. Conker los lee como una textura para desenfocar lo
 * que no está en foco y para el resplandor. */
layout(set = 0, binding = 0) uniform sampler2D zt;
layout(set = 0, binding = 1) uniform usampler2D st;
layout(location = 0) out vec4 o;
void main()
{
    ivec2 p = ivec2(gl_FragCoord.xy);
    uint z = min(uint(roundEven(texelFetch(zt, p, 0).r * 16777215.0)), 0xFFFFFFu);
    uint s = texelFetch(st, p, 0).r;
    o = vec4(uvec4(s, z, z >> 8, z >> 16) & 255u) / 255.0;
}
