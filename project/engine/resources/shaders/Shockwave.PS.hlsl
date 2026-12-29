#include "FullScreen.hlsli"
#include "Common.hlsli"
#include "View.hlsli"

// 広がる輪の所だけ、絵を外へ押し出してゆがませる
struct Param
{
    float2 center;    // 輪の中心（画面の左上が 0、右下が 1）
    float radius;     // 輪の半径（画面の高さが 1）
    float width;      // 輪の太さ
    float strength;   // ゆがみの大きさ（画面の高さが 1）
    float glow;       // 輪に足す光の強さ
    float3 glowColor;
};

ConstantBuffer<Param> gParam : register(b0);
ConstantBuffer<View> gView : register(b2);
Texture2D<float4> gTexture : register(t0);

float4 main(VertexShaderOutput input) : SV_TARGET
{
    float2 aspect = float2(gView.screenSize.x / gView.screenSize.y, 1.0);
    float2 offset = (input.texCoord - gParam.center) * aspect;
    float distanceToCenter = length(offset);
    float ring = saturate(1.0 - abs(distanceToCenter - gParam.radius) / max(gParam.width, 0.001));
    ring = ring * ring * (3.0 - 2.0 * ring);

    float2 direction = offset / max(distanceToCenter, 0.0001) / aspect;
    float4 color = gTexture.Sample(gLinearClamp, input.texCoord - direction * ring * gParam.strength);
    color.rgb += gParam.glowColor * ring * gParam.glow * color.a;
    return color;
}
