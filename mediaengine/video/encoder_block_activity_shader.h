#pragma once

namespace ce::media {

// One output pixel per coding block of the encoder's input frame: the mean,
// over the block's 8x8 parts, of log2(luma variance + 1) on a 10-bit scale.
// Averaging the logarithms of small parts keeps one hard edge in a flat block
// from counting as texture, which is what hides coding errors. Every other
// pixel is enough (a checkerboard over the rows), so a 4K frame costs two
// million reads whatever the block size.
inline constexpr char kEncoderBlockActivityShaderSource[] = R"(
Texture2D<float> activityLuma : register(t0);

float4 VS_Activity(uint id : SV_VertexID) : SV_Position
{
    return float4(id == 1 ? 3.0 : -1.0, id == 2 ? -3.0 : 1.0, 0.0, 1.0);
}

float BlockActivity(float4 position, int size)
{
    uint width, height;
    activityLuma.GetDimensions(width, height);
    int2 last = int2(width, height) - 1;
    int2 origin = int2(position.xy) * size;
    float sum = 0.0;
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
                    int2 p = origin + int2(x + column * 2 + (row & 1), y + row * 2);
                    float code = activityLuma.Load(int3(min(p, last), 0)) * 1023.0;
                    mean += code;
                    square += code * code;
                }
            }
            mean /= 16.0;
            sum += log2(max(square / 16.0 - mean * mean, 0.0) + 1.0);
        }
    }
    return sum * 64.0 / (float)(size * size);
}

float PS_Activity64(float4 position : SV_Position) : SV_Target { return BlockActivity(position, 64); }
float PS_Activity32(float4 position : SV_Position) : SV_Target { return BlockActivity(position, 32); }
float PS_Activity16(float4 position : SV_Position) : SV_Target { return BlockActivity(position, 16); }
)";

}  // namespace ce::media
