#pragma once

namespace ce::media {

// One output pixel per coding block of the encoder's input frame. Red is the
// mean, over the block's 8x8 parts, of log2(luma variance + 1) on a 10-bit
// scale. Averaging the logarithms of small parts keeps one hard edge in a flat
// block from counting as texture, which is what hides coding errors. Every
// other pixel is enough (a checkerboard over the rows), so a 4K frame costs two
// million reads whatever the block size. Green, only in the PS_Change entries,
// is the mean absolute difference to the previous frame at the same pixels.
inline constexpr char kEncoderBlockActivityShaderSource[] = R"(
Texture2D<float> activityLuma : register(t0);
Texture2D<float> previousLuma : register(t1);

float4 VS_Activity(uint id : SV_VertexID) : SV_Position
{
    return float4(id == 1 ? 3.0 : -1.0, id == 2 ? -3.0 : 1.0, 0.0, 1.0);
}

float2 MeasureBlock(float4 position, int size, bool withChange)
{
    uint width, height;
    activityLuma.GetDimensions(width, height);
    int2 last = int2(width, height) - 1;
    int2 origin = int2(position.xy) * size;
    float sum = 0.0;
    float change = 0.0;
    [loop] for (int y = 0; y < size; y += 8)
    {
        [loop] for (int x = 0; x < size; x += 8)
        {
            float mean = 0.0;
            float square = 0.0;
            [unroll] for (int row = 0; row < 4; ++row)
            {
                [unroll] for (int column = 0; column < 4; ++column)
                {
                    int3 p = int3(min(origin + int2(x + column * 2 + (row & 1), y + row * 2), last), 0);
                    float code = activityLuma.Load(p) * 1023.0;
                    mean += code;
                    square += code * code;
                    if (withChange)
                        change += abs(code - previousLuma.Load(p) * 1023.0);
                }
            }
            mean /= 16.0;
            sum += log2(max(square / 16.0 - mean * mean, 0.0) + 1.0);
        }
    }
    float parts = (float)(size * size) / 64.0;
    return float2(sum / parts, change / (parts * 16.0));
}

float2 PS_Activity64(float4 position : SV_Position) : SV_Target { return MeasureBlock(position, 64, false); }
float2 PS_Activity32(float4 position : SV_Position) : SV_Target { return MeasureBlock(position, 32, false); }
float2 PS_Activity16(float4 position : SV_Position) : SV_Target { return MeasureBlock(position, 16, false); }
float2 PS_Change64(float4 position : SV_Position) : SV_Target { return MeasureBlock(position, 64, true); }
float2 PS_Change32(float4 position : SV_Position) : SV_Target { return MeasureBlock(position, 32, true); }
float2 PS_Change16(float4 position : SV_Position) : SV_Target { return MeasureBlock(position, 16, true); }
)";

}  // namespace ce::media
