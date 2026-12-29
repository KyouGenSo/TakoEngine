#include "FullScreen.hlsli"
#include "Common.hlsli"

// 画面の色の調整。トーンマップの前の、リニアの色に掛ける
struct Param
{
    float3 tintColor;  // 画面全体に掛ける色
    float exposure;    // 明るさ（1 で 2 倍、-1 で半分）
    float contrast;    // 1 でそのまま
    float saturation;  // 1 でそのまま、0 で白黒
};

ConstantBuffer<Param> gParam : register(b0);
Texture2D<float4> gTexture : register(t0);

float4 main(VertexShaderOutput input) : SV_TARGET
{
    static const float kMiddleGray = 0.18;
    float4 color = gTexture.Sample(gLinearClamp, input.texCoord);
    float3 graded = color.rgb * gParam.tintColor * exp2(gParam.exposure);
    graded = lerp(dot(graded, float3(0.2126, 0.7152, 0.0722)).xxx, graded, gParam.saturation);
    graded = kMiddleGray * pow(max(graded / kMiddleGray, 0.0), gParam.contrast);
    return float4(max(graded, 0.0), color.a);
}
