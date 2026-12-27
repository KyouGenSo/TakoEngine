#include "TexelSplat.hlsli"

struct VertexShaderOutput
{
    float4 position : SV_POSITION;
    nointerpolation float3 color : COLOR0;
    nointerpolation uint isPrevious : TEXCOORD0;
};

#ifdef FADE
// 4x4 の Bayer の網目（0〜15/16）
float Bayer(uint2 pixel)
{
    static const float kPattern[16] = { 0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5 };
    return kPattern[(pixel.y & 3) * 4 + (pixel.x & 3)] / 16.0;
}
#endif

float4 main(VertexShaderOutput input) : SV_TARGET
{
#ifdef FADE
    // 切り替え中は、前と今の格子点の四角形を網目で分け合う
    const bool isCurrentPixel = Bayer(uint2(input.position.xy)) < gTexelSplat.fade;
    if (isCurrentPixel == (input.isPrevious != 0))
    {
        discard;
    }
#endif
    return float4(input.color, 1.0);
}
