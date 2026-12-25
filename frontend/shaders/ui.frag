// Menu shapes (frontend/vk_ui.cpp). Output is premultiplied: alpha 0 with colour adds light.
// Modes (v_p.x):
//   0 text      uv = font atlas uv; p.y = window px per atlas px, p.z = weight (px), p.w = glow
//   1 panel     uv = px from the centre; p = (hw, hh, chamfer); q = (border px, glow px, inner fill alpha)
//   2 backdrop  the animated night over the whole window; p = (light x, light y, power)
//   3 ring      uv = px from the centre; p = (radius, thickness, arc 0..1); q = (rotation, segments, gap, glow)
//   4 fade bar  uv.x 0..1 across; p = (fade in, fade out); colour fades at both ends
//   5 picture   uv = picture atlas uv; drawn opaque (the atlas alpha is ignored), times the colour
#version 450

layout(push_constant) uniform PC {
  vec2 viewport;
  float time;
  float scale;
} pc;

layout(set = 0, binding = 0) uniform sampler2D u_font;
layout(set = 0, binding = 1) uniform sampler2D u_pics;

layout(location = 0) in vec2 v_uv;
layout(location = 1) in vec4 v_color;
layout(location = 2) flat in vec4 v_p;
layout(location = 3) flat in vec4 v_q;
layout(location = 4) in vec2 v_px;

layout(location = 0) out vec4 o_color;

float hash(vec2 p) {
  p = fract(p * vec2(123.34, 456.21));
  p += dot(p, p + 45.32);
  return fract(p.x * p.y);
}

float noise(vec2 p) {
  vec2 i = floor(p), f = fract(p);
  f = f * f * (3.0 - 2.0 * f);
  return mix(mix(hash(i), hash(i + vec2(1, 0)), f.x), mix(hash(i + vec2(0, 1)), hash(i + vec2(1, 1)), f.x), f.y);
}
float fbm(vec2 p) { return noise(p) * 0.5 + noise(p * 2.03) * 0.25 + noise(p * 4.1) * 0.125 + noise(p * 8.3) * 0.0625; }

// A winter night: fog, falling snow, and a flashlight that shows them (v_p.yz its spot in px, v_p.w its power).
vec4 backdrop() {
  vec2 uv = v_px / pc.viewport;
  float t = pc.time, H = pc.viewport.y;
  vec3 col = mix(vec3(0.016, 0.020, 0.030), vec3(0.034, 0.044, 0.060), smoothstep(0.1, 1.1, uv.y));
  vec2 d = (v_px - v_p.yz) / H;
  float r = length(d * vec2(0.80, 1.0));
  float beam = (exp(-r * r * 9.0) * 0.75 + smoothstep(0.42, 0.34, r) * 0.25) * v_p.w;
  beam *= 0.95 + 0.05 * noise(vec2(t * 3.0, 1.0));
  vec2 fp = v_px / H * 2.2;
  float fog = fbm(fp + vec2(t * 0.035, t * 0.012) + fbm(fp * 1.7 - t * 0.02));
  col += vec3(0.050, 0.060, 0.074) * fog * fog;
  col += vec3(0.170, 0.160, 0.132) * beam * (0.30 + 0.95 * fog);
  // three layers of snow, near ones larger, faster and softer
  for (int i = 0; i < 3; ++i) {
    float k = float(i), size = mix(0.030, 0.105, k * 0.5);
    vec2 p = v_px / H / size;
    p.y -= t * (1.1 + 0.25 * k);
    p.x += sin(t * 0.35 + k * 2.1) * 0.7 + t * 0.22;
    vec2 cell = floor(p), f = fract(p) - 0.5;
    float h = hash(cell + k * 17.0);
    vec2 off = (vec2(hash(cell + 3.1 + k), hash(cell + 9.7 + k)) - 0.5) * 0.66;
    off.x += 0.10 * sin(t * 1.3 + h * 40.0);
    float fl = smoothstep(0.085, 0.02, length(f - off)) * step(0.62, h) * (0.9 - 0.25 * k);
    col += vec3(0.85, 0.92, 1.0) * fl * (0.055 + 0.62 * beam);
  }
  col += (hash(v_px + fract(t) * 91.0) - 0.5) * 0.022;  // film grain
  vec2 vc = uv - 0.5;
  col *= 1.0 - dot(vc, vc) * 1.0;
  return vec4(max(col, vec3(0.0)), 1.0);
}

float chamfer_box(vec2 p, vec2 h, float c) {
  vec2 q = abs(p) - h;
  float box = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0);
  float cut = (abs(p.x) + abs(p.y) - (h.x + h.y - c)) * 0.70710678;
  return c > 0.0 ? max(box, cut) : box;
}

void main() {
  int mode = int(v_p.x + 0.5);
  vec4 c = v_color;
  if (mode == 2) {
    o_color = backdrop();
    return;
  }
  if (mode == 0) {
    float s = texture(u_font, v_uv).r;
    float d = (s - 0.5) * 16.0 * v_p.y + v_p.z;  // atlas spread 8 px each way
    float a = clamp(d + 0.5, 0.0, 1.0);
    // halo inside the distance range only: zero well before the cell's edge (no visible box)
    float halo = smoothstep(0.08, 0.5, s);
    float glow = v_p.w > 0.0 ? v_p.w * halo * halo * (1.0 - a) : 0.0;
    o_color = vec4(c.rgb * c.a * a + c.rgb * c.a * glow * 0.55, c.a * a);
    return;
  }
  if (mode == 1) {
    float d = chamfer_box(v_uv, v_p.yz, v_p.w);
    float border = v_q.x, glow = v_q.y, inner = v_q.z;
    float fill = clamp(0.5 - d, 0.0, 1.0);
    float a;
    if (border > 0.0) {
      float ring = clamp(0.5 - (abs(d + border * 0.5) - border * 0.5), 0.0, 1.0);
      a = max(ring, fill * inner);
    } else {
      a = fill;
    }
    float g = glow > 0.0 ? exp(-max(d, 0.0) / glow) * (1.0 - fill) * 0.45 : 0.0;
    o_color = vec4(c.rgb * c.a * (a + g), c.a * a);
    return;
  }
  if (mode == 3) {
    float r = length(v_uv);
    float d = abs(r - v_p.y) - v_p.z * 0.5;
    float ang = fract((atan(v_uv.y, v_uv.x) - v_q.x) / 6.2831853 + 1.0);
    float a = clamp(0.5 - d, 0.0, 1.0);
    if (ang > v_p.w) a = 0.0;
    if (v_q.y > 0.0) {
      float segp = fract(ang * v_q.y / max(v_p.w, 1e-3));
      a *= step(v_q.z, segp);
    }
    float g = v_q.w > 0.0 ? exp(-max(d, 0.0) / v_q.w) * 0.4 * step(ang, v_p.w) : 0.0;
    o_color = vec4(c.rgb * c.a * (a + g), c.a * a);
    return;
  }
  if (mode == 5) {
    vec3 t = texture(u_pics, v_uv).rgb;
    o_color = vec4(t * c.rgb * c.a, c.a);
    return;
  }
  if (mode == 4) {
    float u = v_uv.x;
    float a = smoothstep(0.0, max(v_p.y, 1e-3), u) * smoothstep(1.0, 1.0 - max(v_p.z, 1e-3), u);
    o_color = vec4(c.rgb * c.a * a, c.a * a * (1.0 - v_q.x));
    return;
  }
  o_color = vec4(1.0, 0.0, 1.0, 1.0);
}
