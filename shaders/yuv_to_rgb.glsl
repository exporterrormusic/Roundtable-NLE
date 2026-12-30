// Decoded YUV(A) pictures -> RGB(A). Included by the shaders that differ only in
// the image they write: {planar,semiplanar}_to_{bgra,rgba16f}.comp.
//
// Planar: a plane each for Y, U and V, and maybe one for alpha. That is what
// FFmpeg's software decoders produce for H.264, ProRes, DNxHR, camera 4:2:2 and
// so on. Semi-planar (INTERLEAVED_CHROMA defined): NV12 and P010, with U and V
// in one plane, from hardware decoders. Samples have 8 to 16 bits and arrive as
// value/255 or value/65535.
//
// Chroma planes may be smaller than the luma plane. Sampling at normalized
// coordinates upsamples them bilinearly, centre-sited, and scales to the output
// size as well.
//
// The numbers come from the source's own matrix, range and bit depth
// (setNumbers in Nv12Converter.cpp), the same decision the CPU path makes
// (ConvertDecodedFrame.cpp), so frames converted either way can sit in one cache.

layout(local_size_x = 16, local_size_y = 16) in;

layout(binding = 0) uniform sampler2D yPlane;
#ifdef INTERLEAVED_CHROMA
layout(binding = 1) uniform sampler2D uvPlane;
#define OUTPUT_BINDING 2
#else
layout(binding = 1) uniform sampler2D uPlane;
layout(binding = 2) uniform sampler2D vPlane;
layout(binding = 3) uniform sampler2D aPlane;   // the Y plane again when there is no alpha
#define OUTPUT_BINDING 4
#endif

layout(push_constant) uniform PushConstants {
    int   width;          // output size
    int   height;
    float lumaOffset;     // black, as a sample value
    float lumaScale;      // sample value -> [0,1]
    float chromaOffset;   // neutral chroma, as a sample value
    float chromaScale;    // sample value -> [-0.5,0.5]
    float alphaScale;     // sample value -> [0,1]; 0 = no alpha plane
    float crToR;
    float cbToG;
    float crToG;
    float cbToB;
} pc;

bool insideOutput(ivec2 pixel)
{
    return pixel.x < pc.width && pixel.y < pc.height;
}

// One texture() call averages at most 2x2 samples. A picture made smaller than
// half its size needs more of them, or fine detail flickers as it moves.
vec4 averageOf(sampler2D plane, vec2 uv)
{
    vec2  size = vec2(pc.width, pc.height);
    ivec2 n    = max(ivec2(round(vec2(textureSize(plane, 0)) / size * 0.5)), ivec2(1));
    vec4  sum  = vec4(0.0);
    for (int y = 0; y < n.y; ++y)
        for (int x = 0; x < n.x; ++x)
            sum += texture(plane, uv + ((vec2(x, y) + 0.5) / vec2(n) - 0.5) / size);
    return sum / float(n.x * n.y);
}

// Straight (not premultiplied) RGBA.
vec4 rgbaAt(ivec2 pixel)
{
    vec2 uv = (vec2(pixel) + 0.5) / vec2(pc.width, pc.height);

#ifdef INTERLEAVED_CHROMA
    vec2  chroma = averageOf(uvPlane, uv).rg;
    float a      = 1.0;
#else
    vec2  chroma = vec2(averageOf(uPlane, uv).r, averageOf(vPlane, uv).r);
    float a      = pc.alphaScale > 0.0 ? averageOf(aPlane, uv).r * pc.alphaScale : 1.0;
#endif
    // Footage has brightness above white and below black. Only the finished
    // colour is cut off: brighter-than-white with some blue in it is a colour
    // that can be shown, and would come out too dark if it were cut to white first.
    float y  = (averageOf(yPlane, uv).r - pc.lumaOffset) * pc.lumaScale;
    float cb = (chroma.r - pc.chromaOffset) * pc.chromaScale;
    float cr = (chroma.g - pc.chromaOffset) * pc.chromaScale;

    return clamp(vec4(y + pc.crToR * cr,
                      y - pc.cbToG * cb - pc.crToG * cr,
                      y + pc.cbToB * cb,
                      a), 0.0, 1.0);
}
