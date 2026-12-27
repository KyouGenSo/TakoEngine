#ifndef TAKO_TEXEL_SPLAT_EYE_HLSLI
#define TAKO_TEXEL_SPLAT_EYE_HLSLI

// カメラの位置のプローブ（アトラスの行 0）を、画面から引く
#include "TexelSplat.hlsli"

Texture2D<float4> gProbeColor : register(t0);
Texture2D<float> gProbeDepth : register(t1);

// 画面の 1 点から見える面
struct EyeSurface
{
    float3 ray;        // カメラからの向き
    uint2 atlasTexel;
    float inverseZ;    // 面の軸に沿った距離の逆数
    float slope;       // 隣の texel との inverseZ の差の大きさ（縦と横の和）
    bool isSky;
};

// offset の向きに 1 texel 進んだときの 1/z の変化。両隣で向きが逆（段差か細い物）なら 0
float EyeSlope(uint2 atlasTile, int2 texel, int2 offset, float inverseZ)
{
    const int2 last = gTexelSplat.size - 1;
    const float before = inverseZ - InverseZ(gProbeDepth[atlasTile + clamp(texel - offset, 0, last)]);
    const float after = InverseZ(gProbeDepth[atlasTile + clamp(texel + offset, 0, last)]) - inverseZ;
    return before * after > 0.0 ? (abs(before) < abs(after) ? before : after) : 0.0;
}

// uv は画面の位置（0〜1）
EyeSurface LoadEye(float2 uv)
{
    const float4 farPoint = mul(float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 1.0, 1.0), gView.viewProjInverse);
    EyeSurface eye;
    eye.ray = farPoint.xyz / farPoint.w - gView.worldPos;

    uint face;
    const float2 position = DirectionToCube(eye.ray, face) * gTexelSplat.size;
    const uint2 texel = min(uint2(position), gTexelSplat.size - 1);
    const uint2 atlasTile = AtlasTexel(0, face, 0);
    const float depth = gProbeDepth[atlasTile + texel];
    eye.atlasTexel = atlasTile + texel;
    // 視線は texel の真ん中を通らないので、ずれた分を補う（しないと、遠くの地面の深度が、すぐ上の水面を追い越す）
    const float inverseZ = InverseZ(depth);
    const float2 slope = float2(EyeSlope(atlasTile, texel, int2(1, 0), inverseZ), EyeSlope(atlasTile, texel, int2(0, 1), inverseZ));
    eye.inverseZ = inverseZ + dot(slope, position - texel - 0.5);
    eye.slope = abs(slope.x) + abs(slope.y);
    eye.isSky = depth >= 1.0;
    return eye;
}

// ray の先の、面の軸に沿った距離が 1 / inverseZ の点の、画面での深度
float EyeDepth(EyeSurface eye, float inverseZ)
{
    const float3 size = abs(eye.ray);
    const float3 worldPos = gView.worldPos + eye.ray / (max(size.x, max(size.y, size.z)) * max(inverseZ, InverseZ(1.0)));
    const float4 clip = mul(float4(worldPos, 1.0), gView.viewProj);
    return clip.z / clip.w;
}

#endif
