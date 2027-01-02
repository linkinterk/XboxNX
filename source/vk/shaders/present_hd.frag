#version 450
/* XboxNX v0.20.74: la imagen final con el filtro. Lo mismo que present.frag (dónde va la
 * imagen, la curva de brillo, el contador), y antes: bordes en escalera suavizados,
 * nitidez según el contraste (la idea de CAS, FidelityFX, AMD, MIT), un poco de relieve
 * entre zonas y de color en lo apagado, y un grano que no se ve y que quita las franjas
 * de los degradados (la pantalla del Xbox era de 16 o 24 bits). */
layout(set = 0, binding = 0) uniform sampler2D img;
layout(set = 0, binding = 1) uniform sampler2D ramp;
layout(set = 0, binding = 2) uniform sampler2D ov;
layout(push_constant) uniform PC {
    vec4 rect;
    vec2 ov_size;
    float gamma_on, ov_on;
    vec4 filtro; /* nitidez, relieve, color, bordes */
};
layout(location = 0) out vec4 o;

float luz(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }

vec3 filtra(vec2 uv)
{
    vec2 px = 1.0 / vec2(textureSize(img, 0));
    vec3 c = textureLod(img, uv, 0.0).rgb;
    vec3 n = textureLod(img, uv + vec2(0.0, -px.y), 0.0).rgb, s = textureLod(img, uv + vec2(0.0, px.y), 0.0).rgb;
    vec3 w = textureLod(img, uv + vec2(-px.x, 0.0), 0.0).rgb, e = textureLod(img, uv + vec2(px.x, 0.0), 0.0).rgb;
    float lc = luz(c), ln = luz(n), ls = luz(s), lw = luz(w), le = luz(e);
    float mn = min(lc, min(min(ln, ls), min(lw, le))), mx = max(lc, max(max(ln, ls), max(lw, le)));
    float cont = mx - mn;

    /* el borde en escalera: el promedio a lo largo del borde, donde hay un salto de verdad */
    vec3 b = c;
    float borde = smoothstep(0.08, 0.25, cont) * filtro.w;
    if (borde > 0.0) {
        vec2 d = vec2(luz(textureLod(img, uv + px * vec2(-0.5, -0.5), 0.0).rgb) - luz(textureLod(img, uv + px * vec2(0.5, 0.5), 0.0).rgb),
                      luz(textureLod(img, uv + px * vec2(0.5, -0.5), 0.0).rgb) - luz(textureLod(img, uv + px * vec2(-0.5, 0.5), 0.0).rgb));
        vec2 dir = vec2(-(d.x + d.y), d.x - d.y); /* a lo largo: perpendicular a la pendiente */
        float k = 1.0 / (min(abs(dir.x), abs(dir.y)) + 0.03);
        dir = clamp(dir * k, vec2(-4.0), vec2(4.0)) * px;
        vec3 a1 = 0.5 * (textureLod(img, uv - dir * 0.1667, 0.0).rgb + textureLod(img, uv + dir * 0.1667, 0.0).rgb);
        vec3 a2 = 0.5 * a1 + 0.25 * (textureLod(img, uv - dir * 0.5, 0.0).rgb + textureLod(img, uv + dir * 0.5, 0.0).rgb);
        float l2 = luz(a2);
        b = mix(c, l2 < mn || l2 > mx ? a1 : a2, borde);
    }

    /* nitidez: más donde hay lugar hasta el negro y el blanco, menos donde ya hay contraste */
    vec3 lo = min(c, min(min(n, s), min(w, e))), hi = max(c, max(max(n, s), max(w, e)));
    vec3 amp = sqrt(clamp(min(lo, 1.0 - hi) / max(hi, vec3(1e-3)), 0.0, 1.0)) * (-0.2 * filtro.x) * (1.0 - 0.7 * borde);
    float am = amp.g;
    vec3 r = clamp((b + (n + s + w + e) * am) / (1.0 + 4.0 * am), lo - 0.03, hi + 0.03);

    float azar = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
    /* relieve: lo que se aparta del promedio de una zona más ancha (4 puntos en cruz) */
    if (filtro.y > 0.0) {
        float R = float(textureSize(img, 0).y) / 90.0, t = azar * 1.5708; /* girada en cada punto: sin copias del borde */
        vec2 u = px * R * vec2(cos(t), sin(t)), v = px * R * vec2(-sin(t), cos(t)) * 0.6;
        float z = luz(textureLod(img, uv + u, 0.0).rgb + textureLod(img, uv - u, 0.0).rgb +
                      textureLod(img, uv + v, 0.0).rgb + textureLod(img, uv - v, 0.0).rgb);
        float l = luz(r), d = l - z / 4.0;
        d *= exp(-d * d * 90.0); /* junto a un salto grande, nada: sería un halo */
        float medio = 4.0 * l * (1.0 - l); /* en lo muy oscuro y lo muy claro, nada */
        r *= max(1.0 + filtro.y * d * medio / max(l, 0.05), 0.0);
    }

    /* color: más a lo apagado que a lo que ya es vivo */
    float l = luz(r), sat = max(r.r, max(r.g, r.b)) - min(r.r, min(r.g, r.b));
    r = mix(vec3(l), r, 1.0 + filtro.z * (1.0 - clamp(sat, 0.0, 1.0)));

    /* el grano: menos de un paso de 1/255 */
    return clamp(r + (azar - 0.5) / 255.0, 0.0, 1.0);
}

void main()
{
    vec2 uv = (gl_FragCoord.xy - rect.xy) / rect.zw;
    vec3 c = vec3(0.0);
    if (uv.x >= 0.0 && uv.y >= 0.0 && uv.x < 1.0 && uv.y < 1.0) {
        c = filtra(uv);
        if (gamma_on > 0.5) {
            vec3 t = (floor(c * 255.0 + 0.5) + 0.5) / 256.0;
            c = vec3(texture(ramp, vec2(t.r, 0.5)).r, texture(ramp, vec2(t.g, 0.5)).g, texture(ramp, vec2(t.b, 0.5)).b);
        }
    }
    if (ov_on > 0.5 && gl_FragCoord.x < ov_size.x && gl_FragCoord.y < ov_size.y) {
        vec4 t = texelFetch(ov, ivec2(gl_FragCoord.xy), 0);
        c = mix(c, t.rgb, t.a);
    }
    o = vec4(c, 1.0);
}
