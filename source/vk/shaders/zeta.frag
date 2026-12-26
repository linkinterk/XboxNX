#version 450
/* XboxNX v0.20.21: la profundidad y el stencil como los guarda el Xbox en la
 * RAM (Z en los 24 bits altos, stencil en los 8 bajos), en un destino RGBA8: el
 * rojo es el byte más bajo. Conker los lee como una textura para desenfocar lo
 * que no está en foco y para el resplandor.
 * v0.20.27: con W-buffer (Halo 2) la gráfica guarda 1 - k/w, y el Xbox, w tal
 * cual: hay que volver a w. Lo que está pegado a la cámara (el arma), en el
 * primer 1/256 con su propio k (vkr.c, near_draw). k 0: Z, sin cambio. */
layout(set = 0, binding = 0) uniform sampler2D zt;
layout(set = 0, binding = 1) uniform usampler2D st;
layout(push_constant) uniform PC { float k, cerca; } pc;
layout(location = 0) out vec4 o;
void main()
{
    ivec2 p = ivec2(gl_FragCoord.xy);
    float d = texelFetch(zt, p, 0).r;
    if (pc.k > 0.0) {
        float kk = pc.k, r = 1.0 - d;
        if (pc.cerca > 0.0 && d < 1.0 / 256.0) {
            kk = pc.cerca;
            r = 1.0 - d * 256.0;
        }
        d = r * 16777215.0 > kk ? kk / (r * 16777215.0) : 1.0;
    }
    uint z = min(uint(roundEven(d * 16777215.0)), 0xFFFFFFu);
    uint s = texelFetch(st, p, 0).r;
    o = vec4(uvec4(s, z, z >> 8, z >> 16) & 255u) / 255.0;
}
