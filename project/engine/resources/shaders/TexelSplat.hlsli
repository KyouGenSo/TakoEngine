#ifndef TAKO_TEXEL_SPLAT_HLSLI
#define TAKO_TEXEL_SPLAT_HLSLI

// 3D ピクセルアート（TexelSplatting.cpp）の共通部。
// 段階化・輪郭・四角形の広げ方は texel-splatting（https://github.com/dylanebert/texel-splatting）から移した
//   MIT License  Copyright (c) 2026 Dylan Ebert
#include "CubeFace.hlsli"
#include "View.hlsli"

// TexelSplatting.cpp の Constants と一致させること
struct TexelSplatParameters
{
    float4 origins[3];   // プローブの位置。番号はアトラスの行（0: カメラの位置、1 と 2: 格子点）
    uint4 faceMasks;     // 行ごとの、アトラスに描いてある面（番号のビット）
    uint4 tiles[3];      // TexelSplat.CS が調べる区画（行 * 6 + 面）
    uint size;           // 1 面の画素数
    uint previousRow;    // 切り替える前の格子点の行（切り替え中でなければ 0）
    uint capacity;       // gSplats に入る四角形の数
    float fade;          // 切り替えの進み（0〜1）
    float inverseNear;   // 1 / z = inverseNear - 深度 * inverseRange
    float inverseRange;
    float bands;         // 明るさ 1 あたりの段数
    float outline;       // 輪郭を暗くする段数
    float highlight;     // 稜線を明るくする段数
    uint outlineWidth;   // 輪郭の太さ（ドットの数）
    float2 padding;
    float4 outlineColor; // 輪郭に混ぜる色。a は混ぜる割合
};

// ドット 1 つ
struct Splat
{
    uint id;       // x: 9 ビット、y: 9 ビット、面: 3 ビット、行: 2 ビット、隣と奥行きが続いている側: 4 ビット（左・右・上・下）
    float z;       // 面の軸に沿った、プローブからの距離
    uint2 color;   // 半精度の r・g・b
};

ConstantBuffer<TexelSplatParameters> gTexelSplat : register(b0);
ConstantBuffer<View> gView : register(b1);

uint2 AtlasTexel(uint row, uint face, uint2 texel)
{
    return uint2(face, row) * gTexelSplat.size + texel;
}

// 1 / z。平面の上では、面の中でまっすぐ変わる
float InverseZ(float depth)
{
    return gTexelSplat.inverseNear - depth * gTexelSplat.inverseRange;
}

float3 ToOKLab(float3 color)
{
    float3 lms = float3(dot(color, float3(0.4122214708, 0.5363325363, 0.0514459929)),
                        dot(color, float3(0.2119034982, 0.6806995451, 0.1073969566)),
                        dot(color, float3(0.0883024619, 0.2817188376, 0.6299787005)));
    lms = pow(max(lms, 0.0), 1.0 / 3.0);
    return float3(dot(lms, float3(0.2104542553, 0.7936177850, -0.0040720468)),
                  dot(lms, float3(1.9779984951, -2.4285922050, 0.4505937099)),
                  dot(lms, float3(0.0259040371, 0.7827717662, -0.8086757660)));
}

float3 FromOKLab(float3 lab)
{
    float3 lms = float3(lab.x + dot(lab.yz, float2(0.3963377774, 0.2158037573)),
                        lab.x + dot(lab.yz, float2(-0.1055613458, -0.0638541728)),
                        lab.x + dot(lab.yz, float2(-0.0894841775, -1.2914855480)));
    lms = lms * lms * lms;
    return max(float3(dot(lms, float3(4.0767416621, -3.3077115913, 0.2309699292)),
                      dot(lms, float3(-1.2684380046, 2.6097574011, -0.3413193965)),
                      dot(lms, float3(-0.0041960863, -0.7034186147, 1.7076147010))), 0.0);
}

// 明るさを段にそろえる。暗い段は青へ、明るい段は黄へ少し寄せる。shift は足す段数
float3 Posterize(float3 color, float shift)
{
    float3 lab = ToOKLab(color);
    lab.x = floor(max(lab.x * gTexelSplat.bands + shift, 0.0) + 0.5) / gTexelSplat.bands;
    lab.z += (min(lab.x, 1.0) - 0.5) * 0.05;
    return FromOKLab(lab);
}

#endif
