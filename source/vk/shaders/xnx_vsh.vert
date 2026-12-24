#version 450
/* XboxNX v0.21.0 — la base de los vertex programs en Vulkan (GPL-3.0).
 *
 * source/vsh_spv.c llena prog() con las instrucciones de cada programa del
 * juego, ya en SPIR-V, mientras corre: aquí solo están las operaciones (las
 * mismas de vsh_glsl.c) y lo que va antes y después. La salida es la de
 * xbox_vsh.vert de h2nx / SSX3NX (GPL-3.0; ver PROVENANCE.md).
 * tools/gen_vsh_spv.py la compila a vsh_spv_tpl.h. */
layout(std430, set = 0, binding = 5) readonly buffer F { vec4 f[]; };

layout(push_constant) uniform PC {
    vec2 inv_size;
    float inv_zmax;
    float fog_mode;
    vec2 fog_param;
    float point_size;
    float point_params;
    uint in_base;
    uint nin;
    uint prog_base;
    uint const_base;
    float squeeze2d;
    float squeeze_all;
    float hud_shift;
    float keep_edges;
    float clip_min, clip_max;
    float clip_mode;
    float vs_flags;     /* 1: sin color especular; 2: con alfa 1 */
} pc;

layout(location = 0) out vec4 v_d0;
layout(location = 1) out vec4 v_d1;
layout(location = 2) out vec4 v_fog;
layout(location = 3) out vec4 v_tex0;
layout(location = 4) out vec4 v_tex1;
layout(location = 5) out vec4 v_tex2;
layout(location = 6) out vec4 v_tex3;
layout(location = 7) out float v_gx;
out gl_PerVertex { vec4 gl_Position; float gl_PointSize; };
invariant gl_Position;

const float FMAX = 3.40282347e38;
vec4 R[12];
vec4 O[13];
vec4 A0;

vec4 f_in(const uint k) { return f[pc.in_base + uint(gl_VertexIndex) * pc.nin + k]; }
vec4 f_c(const uint k) { return f[pc.const_base + k]; }
vec4 f_crel(const int k) { int i = k + int(A0.x); return i >= 0 && i < 192 ? f[pc.const_base + uint(i)] : vec4(0.0); }

/* v0.22.6: precise en todo: Halo 2 dibuja lo mismo en varias pasadas con
 * programas distintos y profundidad EQUAL. Las cuentas de la posición son las
 * mismas en todos, pero el compilador puede juntarlas o reordenarlas según lo
 * que las rodea, y un solo paso de diferencia deja puntos sin dibujar. */
vec4 f_mul(const vec4 a, const vec4 b) { precise vec4 r = clamp(a * b, -FMAX, FMAX); return r; }
float fixinf(float x) { return clamp(x, -FMAX, FMAX); }
vec4 f_add(const vec4 a, const vec4 b) { precise vec4 r = a + b; return r; }
vec4 f_mad(const vec4 a, const vec4 b, const vec4 c) { precise vec4 m = f_mul(a, b); precise vec4 r = m + c; return r; }
vec4 f_dp3(const vec4 a, const vec4 b) { precise vec4 m = f_mul(a, b); precise float s = m.x + m.y + m.z; return vec4(fixinf(s)); }
vec4 f_dph(const vec4 a, const vec4 b) { precise vec4 m = f_mul(a, b); precise float s = m.x + m.y + m.z + b.w; return vec4(fixinf(s)); }
vec4 f_dp4(const vec4 a, const vec4 b) { precise vec4 m = f_mul(a, b); precise float s = m.x + m.y + m.z + m.w; return vec4(fixinf(s)); }
vec4 f_dst(const vec4 a, const vec4 b) { return vec4(1.0, f_mul(a, b).y, a.z, b.w); }
vec4 f_min(const vec4 a, const vec4 b) { return mix(b, a, lessThan(a, b)); }
vec4 f_max(const vec4 a, const vec4 b) { return mix(b, a, greaterThan(a, b)); }
vec4 f_slt(const vec4 a, const vec4 b)
{
    bvec4 l = lessThan(a, b);
    bvec4 z = equal(floatBitsToUint(a), uvec4(0x80000000u)), y = equal(floatBitsToUint(b), uvec4(0u));
    return min(vec4(l) + vec4(z) * vec4(y), vec4(1.0));
}
vec4 f_sge(const vec4 a, const vec4 b) { return vec4(1.0) - f_slt(a, b); }
vec4 f_arl(const vec4 a) { return vec4(floor(a.x + 0.001)); }
vec4 f_rcp(const vec4 a)
{
    float x = a.x;
    float r = x == 0.0 ? uintBitsToFloat((floatBitsToUint(x) & 0x80000000u) | 0x7F800000u) : 1.0 / x;
    return vec4(x == 1.0 ? 1.0 : r);
}
vec4 f_rcc(const vec4 a)
{
    float x = a.x;
    float r = x == 0.0 ? uintBitsToFloat((floatBitsToUint(x) & 0x80000000u) | 0x7F800000u) : 1.0 / x;
    r = r > 0.0 ? clamp(r, 5.42101e-020, 1.8446744e+19) : clamp(r, -1.8446744e+19, -5.42101e-020);
    return vec4(x == 1.0 ? 1.0 : r);
}
vec4 f_rsq(const vec4 a)
{
    float x = abs(a.x);
    return vec4(x == 1.0 ? 1.0 : x == 0.0 ? uintBitsToFloat(0x7F800000u) : inversesqrt(x));
}
vec4 f_exp(const vec4 a) { float t = floor(a.x); return vec4(exp2(t), a.x - t, exp2(a.x), 1.0); }
vec4 f_log(const vec4 a)
{
    float t = abs(a.x);
    uint u = floatBitsToUint(t);
    if (u == 0u)
        return vec4(uintBitsToFloat(0xFF800000u), 1.0, uintBitsToFloat(0xFF800000u), 1.0);
    if (u == 0x7F800000u)
        return vec4(t, 1.0, t, 1.0);
    return vec4(float(int((u >> 23) & 0xFFu) - 127), uintBitsToFloat((u & 0x7FFFFFu) | 0x3F800000u), log2(t), 1.0);
}
vec4 f_lit(const vec4 a)
{
    float p = clamp(a.w, -127.9961, 127.9961);
    return vec4(1.0, max(a.x, 0.0), a.x > 0.0 && a.y > 0.0 ? pow(a.y, p) : 0.0, 1.0);
}

float fog_factor(float d)
{
    if (pc.fog_mode == 0.0)
        return 1.0;
    float px = pc.fog_param.x, py = pc.fog_param.y, fo;
    int m = int(pc.fog_mode + 0.5);
    if (m == 0x800 || m == 0x802)
        fo = px + exp2(d * py * 16.0) - 1.5;
    else if (m == 0x801 || m == 0x803)
        fo = px + exp2(-d * d * py * py * 32.0) - 1.5;
    else
        fo = px + d * py - 1.0;
    if (m == 0x802 || m == 0x803 || m == 0x804)
        fo = abs(fo);
    if (isnan(fo))
        fo = 1.0;
    return clamp(fo, 0.0, 1.0);
}

void prog() { }

void main()
{
    for (int i = 0; i < 12; i++)
        R[i] = vec4(0.0);
    for (int i = 0; i < 13; i++)
        O[i] = vec4(0.0, 0.0, 0.0, 1.0);
    A0 = vec4(0.0);
    prog();

    vec4 pos = O[0];
    float w = pos.w;
    precise vec2 ndc = pos.xy * pc.inv_size * 2.0 - 1.0;
    if (pc.squeeze_all > 0.5)
        ndc.x *= pc.squeeze2d;
    else if (w == 1.0 && pc.keep_edges < 1.5 && (pc.keep_edges < 0.5 || abs(ndc.x) < 0.999))
        ndc.x = ndc.x * pc.squeeze2d + pc.hud_shift;
    precise float rw = w == 0.0 ? 1.884467e19 : 1.0 / w;
    if (abs(rw) > 1.884467e19) rw = rw < 0.0 ? -1.884467e19 : 1.884467e19;
    precise float zc = pc.inv_zmax < 0.0 ? w + pc.inv_zmax : pos.z * pc.inv_zmax / rw;
    precise vec4 gp = vec4(ndc / rw, zc, w);
    gl_Position = gp;
    vec4 d1 = O[4];
    if (pc.vs_flags == 1.0) d1 = vec4(0.0);
    if (pc.vs_flags == 2.0) d1.w = 1.0;
    v_d0 = clamp(O[3], 0.0, 1.0); v_d1 = clamp(d1, 0.0, 1.0);
    v_fog = vec4(fog_factor(O[5].x), 0.0, 0.0, 0.0);
    v_tex0 = O[9]; v_tex1 = O[10]; v_tex2 = O[11]; v_tex3 = O[12];
    v_gx = pos.x * pc.inv_size.x;
    gl_PointSize = pc.point_params > 0.0 ? clamp(O[6].x, 1.0, 64.0) * pc.point_params : pc.point_size;
}
