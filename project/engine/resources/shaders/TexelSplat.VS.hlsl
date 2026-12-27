// ドットを、プローブの面に平行な四角形としてワールドに置く（頂点は 6 つで 1 枚）
#include "TexelSplat.hlsli"

StructuredBuffer<Splat> gSplats : register(t0); // 一覧からあふれた番号は 0 が読めて、面積の無い四角形になる

struct VertexShaderOutput
{
    float4 position : SV_POSITION;
    nointerpolation float3 color : COLOR0;
    nointerpolation uint isPrevious : TEXCOORD0;
};

VertexShaderOutput main(uint vertexId : SV_VertexID)
{
    const Splat splat = gSplats[vertexId / 6];
    const uint2 texel = uint2(splat.id, splat.id >> 9) & 511;
    const uint face = (splat.id >> 18) & 7;
    const uint row = (splat.id >> 21) & 3;
    const uint4 sameDepth = (splat.id >> uint4(23, 24, 25, 26)) & 1; // 左・右・上・下
    const float3 origin = gTexelSplat.origins[row].xyz;
    const float2 center = (texel + 0.5) / gTexelSplat.size;

    // 隣と奥行きが違う側は 1 ドット分まで広げて、別の位置から見たときの隙間をふさぐ
    const float3 toSplat = normalize(origin + CubeDirection(center, face) * splat.z - gView.worldPos);
    const float cosine = max(abs(dot(toSplat, CubeDirection(0.5, face))), 0.14);
    const float tangent = sqrt(1.0 - cosine * cosine) / cosine;
    const float tight = 0.575 / gTexelSplat.size + 0.0005 * tangent;
    const float wide = 1.0 / gTexelSplat.size;
    const float4 reach = lerp(wide, tight, sameDepth);

    static const uint2 kCorners[6] = { uint2(0, 0), uint2(1, 0), uint2(0, 1), uint2(0, 1), uint2(1, 0), uint2(1, 1) };
    const uint2 corner = kCorners[vertexId % 6];
    const float2 uv = center + float2(corner.x ? reach.y : -reach.x, corner.y ? reach.w : -reach.z);

    VertexShaderOutput output;
    output.position = mul(float4(origin + CubeDirection(uv, face) * splat.z, 1.0), gView.viewProj);
    // 同じ平面のドットどうしは、重なる所の深度が等しく、描く順番（毎フレーム変わる）で色が決まってしまう。
    // 重なるのは 3 つ先までなので（斜めから見るほど広い）、4x4 で違う 16 段に分けて奥へずらす。1 段は、1 の近くの float の刻み 2 つ分
    output.position.z += ((texel.x & 3) + (texel.y & 3) * 4) * 1.2e-7 * output.position.w;
    output.position.z = min(output.position.z, output.position.w);
    output.color = float3(f16tof32(splat.color.x), f16tof32(splat.color.x >> 16), f16tof32(splat.color.y));
    output.isPrevious = row == gTexelSplat.previousRow;
    return output;
}
