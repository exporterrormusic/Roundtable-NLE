// Clip sampling and blending shared by every transition_*.comp shader.
// Include after the sourceA / sourceB samplers and the push constants.

// Clip opacity masks, sampled in clip space exactly like composite.comp does.
layout(binding = 4) uniform sampler2D maskA;
layout(binding = 5) uniform sampler2D maskB;

// Everything composite.comp applies to a layer in clip space, so a clip looks
// the same inside a transition as outside it. Matches TransitionClipParams.
struct ClipSource {
    mat4  transform;      // Viewport UV -> clip UV
    mat4  motionStart;    // transform at shutter exposure start
    mat4  motionEnd;      // transform at shutter exposure end
    vec4  crop;           // (L, R, T, B)
    vec4  content;        // Non-transparent bounds (L, T, R, B)
    float opacity;
    int   motionSamples;  // 1 = no motion blur, max 8
    int   hasMask;
    int   isPMA;          // 1 = premultiplied alpha (Spine, native-alpha video)
    int   swapRB;
    int   pad0;
    int   pad1;
    int   pad2;
};
layout(std430, binding = 3) readonly buffer Sources {
    ClipSource a;
    ClipSource b;
} src;

vec4 premultiply(vec4 c) { return vec4(c.rgb * c.a, c.a); }

vec4 unpremultiply(vec4 c) {
    return c.a > 0.00001 ? vec4(c.rgb / c.a, c.a) : vec4(0.0);
}

// One sample of a clip at clip UV 'uv', with straight alpha.
vec4 sampleClip(sampler2D tex, sampler2D maskTex, ClipSource s, vec2 uv,
                bool packed) {
    // Out-of-bounds = transparent
    if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0)
        return vec4(0.0);
    if (uv.x < s.crop.x || uv.x > (1.0 - s.crop.y) ||
        uv.y < s.crop.z || uv.y > (1.0 - s.crop.w))
        return vec4(0.0);
    if (uv.x < s.content.x || uv.x > s.content.z ||
        uv.y < s.content.y || uv.y > s.content.w)
        return vec4(0.0);

    vec4 color;
    if (packed) {
        // Packed-alpha: top half = RGB, bottom half = alpha greyscale
        vec2 rgbUV   = vec2(uv.x, uv.y * 0.5);
        vec2 alphaUV = vec2(uv.x, uv.y * 0.5 + 0.5);
        color = vec4(texture(tex, rgbUV).rgb, texture(tex, alphaUV).r);
    } else {
        color = texture(tex, uv);
    }
    if (s.swapRB != 0) color = color.bgra;
    if (s.isPMA != 0)  color = unpremultiply(color);
    if (s.hasMask != 0) color.a *= texture(maskTex, uv).r;
    color.a *= s.opacity;
    return color;
}

vec2 clipUV(mat4 xform, vec2 uv) {
    vec4 t = xform * vec4(uv, 0.0, 1.0);
    return t.w == 0.0 ? vec2(-1.0) : t.xy / t.w;
}

// Sample a clip at 'uv', the transition-effect UV (viewport space [0,1]).
vec4 sampleSource(sampler2D tex, sampler2D maskTex, ClipSource s, vec2 uv,
                  bool packed) {
    if (s.motionSamples <= 1)
        return sampleClip(tex, maskTex, s, clipUV(s.transform, uv), packed);

    vec4 sum = vec4(0.0);
    int count = min(s.motionSamples, 8);
    for (int i = 0; i < count; ++i) {
        float phase = (float(i) + 0.5) / float(count);
        vec2 at = mix(clipUV(s.motionStart, uv), clipUV(s.motionEnd, uv), phase);
        sum += premultiply(sampleClip(tex, maskTex, s, at, packed));
    }
    return unpremultiply(sum / float(count));
}

vec4 sampleA(vec2 uv) {
    return sampleSource(sourceA, maskA, src.a, uv, pc.param3 > 0.5);
}

vec4 sampleB(vec2 uv) {
    return sampleSource(sourceB, maskB, src.b, uv, pc.param4 > 0.5);
}

// mix() for straight-alpha colours. Colour is weighted by coverage, so the
// hidden pixels outside a mask never tint the other clip. Identical to mix()
// when both colours are opaque.
vec4 mixSrc(vec4 a, vec4 b, float t) {
    return unpremultiply(mix(premultiply(a), premultiply(b), t));
}
