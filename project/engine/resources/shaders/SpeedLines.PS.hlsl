#include "FullScreen.hlsli"
#include "Common.hlsli"
#include "View.hlsli"

// 漫画の集中線。中心から外へ向かう線を、画面の端に重ねる
struct Param
{
    float2 center;     // 線が集まる所（画面の左上が 0、右下が 1）
    float amount;      // 線の濃さ
    float density;     // 線の数
    float innerRadius; // 線が始まる半径（画面の高さが 1）
    float fps;         // 線の形が変わる速さ（1 秒の回数）
    float3 color;
};

ConstantBuffer<Param> gParam : register(b0);
ConstantBuffer<View> gView : register(b2);
Texture2D<float4> gTexture : register(t0);

float Hash(float2 p)
{
    return frac(sin(dot(p, float2(127.1, 311.7))) * 43758.5453);
}

float4 main(VertexShaderOutput input) : SV_TARGET
{
    float4 color = gTexture.Sample(gLinearClamp, input.texCoord);
    float2 offset = (input.texCoord - gParam.center) * float2(gView.screenSize.x / gView.screenSize.y, 1.0);

    float turn = atan2(offset.y, offset.x) / 6.2831853 + 0.5;
    float cell = floor(turn * gParam.density);
    float2 seed = float2(cell, floor(gView.time * gParam.fps));
    float across = abs(frac(turn * gParam.density) - 0.5) * 2.0;

    // 線ごとに、長さと太さを変える。外へ行くほど太い
    float start = gParam.innerRadius * (1.0 + Hash(seed) * 0.9);
    float along = saturate((length(offset) - start) / 0.5);
    float streak = step(0.45, Hash(seed + 17.0)) * step(across, along * lerp(0.4, 1.0, Hash(seed + 5.0)));
    color.rgb = lerp(color.rgb, gParam.color * color.a, streak * gParam.amount);
    return color;
}
