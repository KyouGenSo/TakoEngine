#ifndef TAKO_SKY_LIGHT_HLSLI
#define TAKO_SKY_LIGHT_HLSLI

#include "Common.hlsli"

// 空から届く光。中身は SkyLight.cpp が、この下のどれかを読むシェーダーで描くときに渡す

// SkyLight.h の Constants と一致させること
cbuffer SkyLightConstants : register(b5)
{
    float4x4 gWorldToSky; // ワールドの向きを、回す前の空の画像の中の向きにする
    float gSkyIntensity;  // 0 なら空が無い（2 枚のキューブマップには何も入っていない）
    float gSkyMaxMip;     // gSkySpecularMap の一番ぼけた段
};

TextureCube<float4> gSkySpecularMap : register(t10); // 鏡面反射用。粗い面ほど下の段を読む
TextureCube<float4> gSkyDiffuseMap : register(t11);  // 拡散反射用
Texture2D<float2> gBrdfLut : register(t12);          // 全方向から同じ光が来たときに鏡面反射で返る割合（x: NdotV、y: 粗さ）。f0 * r + g

// 粗さ roughness の面が、direction を中心に受ける空の光。段と粗さの関係は SkyLight.cpp の LevelToRoughness の逆
float3 SampleSkySpecular(float3 direction, float roughness)
{
    float level = gSkyMaxMip * roughness * (2.0 - roughness);
    return gSkySpecularMap.SampleLevel(gLinearClamp, mul(direction, (float3x3)gWorldToSky), level).rgb * gSkyIntensity;
}

// 法線 N の面が受ける空の光。白い面の明るさになる
float3 SampleSkyDiffuse(float3 N)
{
    return gSkyDiffuseMap.SampleLevel(gLinearClamp, mul(N, (float3x3)gWorldToSky), 0.0).rgb * gSkyIntensity;
}

#endif
