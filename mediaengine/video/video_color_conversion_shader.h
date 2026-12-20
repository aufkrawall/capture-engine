#pragma once

namespace ce::video_color {

inline constexpr char kRgbColorConversionShaderSource[] = R"(
Texture2D texIn : register(t0);
SamplerState sam : register(s0);

cbuffer CopyCB : register(b0)
{
    uint colorTransform;
    // PS_YuvY/PS_YuvUV: 1 = 8-bit, 2 = BT.2020 matrix, 4 = full range; bits 3-4 (also
    // PS_P010UV): chroma layout, 0 = 4:2:0, 1 = 4:2:2, 2 = 4:4:4 (ChromaLayout()).
    uint yuvFlags;
    float2 outputInvSize;  // 1 / luma size
    float _reserved;
    float sdrWhiteNits;
    float2 _pad1;
};

struct VS_OUT {
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD;
};

VS_OUT VS_Main(uint id : SV_VertexID) {
    VS_OUT o;
    o.uv  = float2((id == 1) ? 2.0f : 0.0f, (id == 2) ? 2.0f : 0.0f);
    o.pos = float4(o.uv.x * 2.0f - 1.0f, 1.0f - o.uv.y * 2.0f, 0.0f, 1.0f);
    return o;
}

float3 LinearToSRGB(float3 c)
{
    float3 lo = c * 12.92;
    float3 hi = 1.055 * pow(max(c, 0.0), 1.0 / 2.4) - 0.055;
    return float3(c.r < 0.0031308 ? lo.r : hi.r,
                  c.g < 0.0031308 ? lo.g : hi.g,
                  c.b < 0.0031308 ? lo.b : hi.b);
}

float LinearNitsToPQ(float nits)
{
    const float m1 = 0.1593017578125;
    const float m2 = 78.84375;
    const float c1 = 0.8359375;
    const float c2 = 18.8515625;
    const float c3 = 18.6875;
    float normalized = saturate(max(nits, 0.0) / 10000.0);
    float p = pow(normalized, m1);
    return pow((c1 + c2 * p) / (1.0 + c3 * p), m2);
}

float3 ScRgbToHdr10(float3 scRgb)
{
    // Desktop Duplication/WGC FP16 is linear scRGB: Rec.709 primaries and
    // 1.0 == 80 nits. Preserve extended highlights through the primary
    // conversion, then encode absolute luminance with ST 2084.
    float3 rec2020 = float3(0.6274040 * scRgb.r + 0.3292820 * scRgb.g + 0.0433136 * scRgb.b,
                            0.0690970 * scRgb.r + 0.9195400 * scRgb.g + 0.0113612 * scRgb.b,
                            0.0163916 * scRgb.r + 0.0880132 * scRgb.g + 0.8955950 * scRgb.b);
    return float3(LinearNitsToPQ(rec2020.r * 80.0), LinearNitsToPQ(rec2020.g * 80.0),
                  LinearNitsToPQ(rec2020.b * 80.0));
}

float PQToLinearNits(float pq)
{
    const float m1 = 0.1593017578125;
    const float m2 = 78.84375;
    const float c1 = 0.8359375;
    const float c2 = 18.8515625;
    const float c3 = 18.6875;
    float p = pow(saturate(pq), 1.0 / m2);
    float normalized = pow(max(p - c1, 0.0) / max(c2 - c3 * p, 0.000001), 1.0 / m1);
    return normalized * 10000.0;
}

float3 Rec2020ToRec709(float3 rec2020)
{
    return float3(1.6604910 * rec2020.r - 0.5876411 * rec2020.g - 0.0728499 * rec2020.b,
                  -0.1245505 * rec2020.r + 1.1328999 * rec2020.g - 0.0083494 * rec2020.b,
                  -0.0181508 * rec2020.r - 0.1005789 * rec2020.g + 1.1187297 * rec2020.b);
}

float3 CompressRec709Gamut(float3 rgb, float luminance)
{
    // Pull only out-of-gamut chroma toward the equal-luminance neutral axis.
    // This preserves luminance and hue direction much better than clipping
    // individual channels, at negligible cost and without another GPU pass.
    float3 neutral = luminance.xxx;
    float minChannel = min(rgb.r, min(rgb.g, rgb.b));
    if (minChannel < 0.0) {
        float chromaScale = luminance / max(luminance - minChannel, 0.000001);
        rgb = lerp(neutral, rgb, saturate(chromaScale));
    }
    float maxChannel = max(rgb.r, max(rgb.g, rgb.b));
    if (maxChannel > 1.0) {
        float chromaScale = (1.0 - luminance) / max(maxChannel - luminance, 0.000001);
        rgb = lerp(neutral, rgb, saturate(chromaScale));
    }
    return saturate(rgb);
}

float ToneMapBt2390Nits(float nits, float dstPeakNits, float srcPeakNits)
{
    if (nits <= 0.0)
        return 0.0;
    float eMax = LinearNitsToPQ(srcPeakNits);
    if (eMax <= 0.000001)
        return min(nits, dstPeakNits);
    float maxLum = LinearNitsToPQ(dstPeakNits) / eMax;
    float ks = 1.5 * maxLum - 0.5;
    float e1 = min(LinearNitsToPQ(nits) / eMax, 1.0);
    if (e1 <= ks)
        return nits;
    float t = (e1 - ks) / max(1.0 - ks, 0.000001);
    float t2 = t * t;
    float t3 = t2 * t;
    float e2 = (2.0 * t3 - 3.0 * t2 + 1.0) * ks + (t3 - 2.0 * t2 + t) * (1.0 - ks) +
               (-2.0 * t3 + 3.0 * t2) * maxLum;
    return PQToLinearNits(e2 * eMax);
}

float3 AbsoluteNitsToSdrWithWhite(float3 rec709Nits, float whiteNits)
{
    // Pull negative Rec.2020->Rec.709 out-of-gamut channels toward equal-luminance
    // neutral, then apply ITU-R BT.2390 EETF on max(R, G, B) so midtones stay 1:1
    // linear and bright saturated HDR colors keep their chroma without grey washout.
    float lum = max(dot(rec709Nits, float3(0.2126, 0.7152, 0.0722)), 0.0);
    float3 rgb = rec709Nits;
    float minChannel = min(rgb.r, min(rgb.g, rgb.b));
    if (minChannel < 0.0) {
        float chromaScale = lum / max(lum - minChannel, 0.000001);
        rgb = lerp(lum.xxx, rgb, saturate(chromaScale));
    }
    rgb = max(rgb, 0.0);
    float maxChannel = max(rgb.r, max(rgb.g, rgb.b));
    if (maxChannel <= 0.000001)
        return float3(0.0, 0.0, 0.0);
    float srcPeak = max(1000.0, whiteNits * 4.0);
    float mappedPeak = ToneMapBt2390Nits(maxChannel, whiteNits, srcPeak);
    float scale = (mappedPeak / whiteNits) / maxChannel;
    return LinearToSRGB(saturate(rgb * scale));
}

float3 AbsoluteNitsToSdr(float3 rec709Nits)
{
    return AbsoluteNitsToSdrWithWhite(rec709Nits, max(sdrWhiteNits, 80.0));
}

float3 ScRgbToSdr(float3 scRgb)
{
    // The Windows advanced-color composition is linear scRGB with 1.0 = 80 nits.
    return AbsoluteNitsToSdr(scRgb * 80.0);
}

float3 Hdr10ToSdr(float3 pqRec2020)
{
    float3 rec2020Nits = float3(PQToLinearNits(pqRec2020.r), PQToLinearNits(pqRec2020.g),
                                PQToLinearNits(pqRec2020.b));
    return AbsoluteNitsToSdrWithWhite(Rec2020ToRec709(rec2020Nits), 203.0);
}

uint ChromaLayout()
{
    return (yuvFlags >> 3) & 3u;
}

float P010UnormFromCode(float code)
{
    // P010 stores each 10-bit code in the high bits of a 16-bit component.
    // Rendering the exact code*64 UNORM value also keeps the low six bits zero.
    return floor(clamp(code, 0.0, 1023.0) + 0.5) * (64.0 / 65535.0);
}

float3 PqP2020ToYcbcr(float3 rgb)
{
    // BT.2020 non-constant-luminance matrix, then the 10-bit code mapping.
    // When sdrWhiteNits >= 1.0 (full-range HDR output), use the full
    // 0-1023 code range; otherwise map to the standard video-range
    // 10-bit codes: Y=64..940 and Cb/Cr=64..960 around neutral 512.
    float y = dot(rgb, float3(0.2627, 0.6780, 0.0593));
    float cb = (rgb.b - y) / 1.8814;
    float cr = (rgb.r - y) / 1.4746;
    if (sdrWhiteNits >= 1.0) {
        return float3(1023.0 * y, 512.0 + 1023.0 * cb, 512.0 + 1023.0 * cr);
    }
    return float3(64.0 + 876.0 * y, 512.0 + 896.0 * cb, 512.0 + 896.0 * cr);
}

// The luma passes are functions so the packed P010 ingress pass
// (packed_p010_shader.h) evaluates the identical expression.
float P010LumaUnorm(VS_OUT input)
{
    float3 rgb = saturate(texIn.Sample(sam, input.uv).rgb);
    float yCode = PqP2020ToYcbcr(rgb).x;
    return P010UnormFromCode(yCode);
}

float4 PS_P010Y(VS_OUT input) : SV_TARGET
{
    return float4(P010LumaUnorm(input), 0.0, 0.0, 1.0);
}

float4 PS_P010UV(VS_OUT input) : SV_TARGET
{
    // The chroma target is half-resolution. Convert each of the four
    // corresponding R'G'B' samples to limited-range Y'CbCr individually
    // (per BT.2100 NCL), then average the Cb and Cr values. Averaging
    // the non-linear chroma codes directly preserves perceptual uniformity
    // across subsamples and is algebraically equivalent to averaging the
    // PQ-domain R'G'B' first (the matrix row-sum identity cancels).
    // Rec.2100 4:2:0 chroma is top-left co-sited. Linear sampling at these
    // four phase points forms a separable 1-2-1 low-pass centered on the even
    // luma sample. Its horizontal phase also matches SDR's left siting, so
    // desktop/ClearType chroma is not shifted by an extra half luma pixel.
    // 4:4:4 converts its own pixel. 4:2:2 chroma rows are luma rows, so only
    // the horizontal 1-2-1 remains, at the same phase.
    uint layout = ChromaLayout();
    if (layout == 2u) {
        float3 c = PqP2020ToYcbcr(texIn.Sample(sam, input.uv).rgb);
        return float4(P010UnormFromCode(c.y), P010UnormFromCode(c.z), 0.0, 1.0);
    }
    if (layout == 1u) {
        float3 left = PqP2020ToYcbcr(texIn.Sample(sam, input.uv - float2(outputInvSize.x, 0.0)).rgb);
        float3 right = PqP2020ToYcbcr(texIn.Sample(sam, input.uv).rgb);
        float2 rowChroma = (float2(left.y, left.z) + float2(right.y, right.z)) * 0.5;
        return float4(P010UnormFromCode(rowChroma.x), P010UnormFromCode(rowChroma.y), 0.0, 1.0);
    }
    float2 topLeftPhase = input.uv - outputInvSize;
    float3 c1 = PqP2020ToYcbcr(texIn.Sample(sam, topLeftPhase).rgb);
    float3 c2 = PqP2020ToYcbcr(texIn.Sample(sam, topLeftPhase + float2(outputInvSize.x, 0.0)).rgb);
    float3 c3 = PqP2020ToYcbcr(texIn.Sample(sam, topLeftPhase + float2(0.0, outputInvSize.y)).rgb);
    float3 c4 = PqP2020ToYcbcr(texIn.Sample(sam, topLeftPhase + outputInvSize).rgb);
    float2 chroma = (float2(c1.y, c1.z) + float2(c2.y, c2.z) + float2(c3.y, c3.z) + float2(c4.y, c4.z)) * 0.25;
    return float4(P010UnormFromCode(chroma.x), P010UnormFromCode(chroma.y), 0.0, 1.0);
}

float3 SdrRgbToYcbcrCodes(float3 rgb)
{
    // Gamma-encoded R'G'B' through the BT.709 (or BT.2020 non-constant-
    // luminance) matrix, then the 8- or 10-bit code mapping: full range uses
    // every code, video range Y=16..235 / C=16..240 scaled to the bit depth.
    bool bt2020 = (yuvFlags & 2u) != 0u;
    float kr = bt2020 ? 0.2627 : 0.2126;
    float kb = bt2020 ? 0.0593 : 0.0722;
    float y = kr * rgb.r + (1.0 - kr - kb) * rgb.g + kb * rgb.b;
    float cb = (rgb.b - y) / (2.0 * (1.0 - kb));
    float cr = (rgb.r - y) / (2.0 * (1.0 - kr));
    bool eightBit = (yuvFlags & 1u) != 0u;
    float maxCode = eightBit ? 255.0 : 1023.0;
    float neutral = eightBit ? 128.0 : 512.0;
    if ((yuvFlags & 4u) != 0u) {
        return float3(maxCode * y, neutral + maxCode * cb, neutral + maxCode * cr);
    }
    float scale = eightBit ? 1.0 : 4.0;
    return float3(scale * (16.0 + 219.0 * y), neutral + scale * 224.0 * cb, neutral + scale * 224.0 * cr);
}

float YuvUnormFromCode(float code)
{
    if ((yuvFlags & 1u) != 0u) {
        return floor(clamp(code, 0.0, 255.0) + 0.5) / 255.0;
    }
    return P010UnormFromCode(code);
}

float YuvLumaUnorm(VS_OUT input)
{
    float3 rgb = saturate(texIn.Sample(sam, input.uv).rgb);
    return YuvUnormFromCode(SdrRgbToYcbcrCodes(rgb).x);
}

float4 PS_YuvY(VS_OUT input) : SV_TARGET
{
    return float4(YuvLumaUnorm(input), 0.0, 0.0, 1.0);
}

float4 PS_YuvUV(VS_OUT input) : SV_TARGET
{
    // SDR 4:2:0 uses left siting: horizontally co-sited with the even luma
    // column, vertically between the two luma rows. At this half-resolution
    // pixel's centre (between luma columns 2x and 2x+1 and between rows 2y and
    // 2y+1), two bilinear taps one luma pixel apart form the 1-2-1 horizontal
    // low-pass centred on column 2x and average the two rows. The matrix is
    // linear, so averaging R'G'B' first equals averaging Cb/Cr. 4:2:2 chroma
    // rows are luma rows, so the same taps read one row; 4:4:4 reads its pixel.
    float3 rgb;
    if (ChromaLayout() == 2u) {
        rgb = texIn.Sample(sam, input.uv).rgb;
    } else {
        float3 left = texIn.Sample(sam, input.uv - float2(outputInvSize.x, 0.0)).rgb;
        float3 right = texIn.Sample(sam, input.uv).rgb;
        rgb = (left + right) * 0.5;
    }
    float3 codes = SdrRgbToYcbcrCodes(saturate(rgb));
    return float4(YuvUnormFromCode(codes.y), YuvUnormFromCode(codes.z), 0.0, 1.0);
}

float4 PS_Main(VS_OUT input) : SV_TARGET {
    float4 c = texIn.Sample(sam, input.uv);
    if (colorTransform == 1) {
        c.rgb = LinearToSRGB(saturate(c.rgb));
    } else if (colorTransform == 2) {
        c.rgb = ScRgbToHdr10(c.rgb);
    } else if (colorTransform == 3) {
        c.rgb = ScRgbToSdr(c.rgb);
    } else if (colorTransform == 4) {
        c.rgb = Hdr10ToSdr(c.rgb);
    }
    // A presented backbuffer's alpha is not a content-coverage contract. Games
    // commonly leave it at zero, while an injected overlay writes non-zero
    // alpha. The VideoProcessor may honor that per-pixel alpha and would then
    // discard the game while retaining only the overlay. Every prepared video
    // frame is an opaque whole-frame image, irrespective of source alpha.
    c.a = 1.0;
    return c;  // Render target format handles packing / channel layout
}
)";

}  // namespace ce::video_color
