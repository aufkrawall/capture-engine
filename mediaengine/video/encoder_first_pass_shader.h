#pragma once

namespace ce::media {

// The encoder's input frame at a quarter of its width and height, luma only: four bilinear samples between the pixels
// make the exact mean of 4x4. The chroma plane of the small frame stays grey.
inline constexpr char kEncoderFirstPassShaderSource[] = R"(
Texture2D<float> frameLuma : register(t0);
SamplerState bilinear : register(s0);

float4 VS_FirstPass(uint id : SV_VertexID) : SV_Position
{
    return float4(id == 1 ? 3.0 : -1.0, id == 2 ? -3.0 : 1.0, 0.0, 1.0);
}

float PS_FirstPass(float4 position : SV_Position) : SV_Target
{
    uint width, height;
    frameLuma.GetDimensions(width, height);
    float2 pixel = 1.0 / float2(width, height);
    float2 center = floor(position.xy) * 4.0 + 2.0;
    return 0.25 * (frameLuma.SampleLevel(bilinear, (center + float2(-1.0, -1.0)) * pixel, 0) +
                   frameLuma.SampleLevel(bilinear, (center + float2(1.0, -1.0)) * pixel, 0) +
                   frameLuma.SampleLevel(bilinear, (center + float2(-1.0, 1.0)) * pixel, 0) +
                   frameLuma.SampleLevel(bilinear, (center + float2(1.0, 1.0)) * pixel, 0));
}
)";

}  // namespace ce::media
