// 格子点のアトラスから、画面に入るドットの一覧と描画の引数を作る（TexelSplatting.cpp が Reset → Build の順に流す）
#include "TexelSplat.hlsli"

Texture2D<float4> gProbeColor : register(t0);
Texture2D<float> gProbeDepth : register(t1);
RWStructuredBuffer<Splat> gSplats : register(u0);
RWStructuredBuffer<uint> gDrawArguments : register(u1); // D3D12_DRAW_ARGUMENTS

static const float kViewMargin = 0.1;      // 画面の外へ広げて残す幅
static const float kGap = 0.015;           // 奥行きがこの割合より離れていれば、別の物の境目とみなす
static const float kSlopeTolerance = 0.6;  // 斜めの面で、隣との差がこの割合まで予測からずれてよい
static const float kSameDepth = 0.002;     // 奥行きの差がこの割合より小さければ、四角形を隣へ広げない
static const float kCreaseCosine = 0.7;    // 面の向きの内積がこれより小さければ稜線
static const float kFlatTolerance = 0.004; // 並んだ 3 つの 1/z の、直線からのずれがこの割合までなら平らとみなす

struct Probe
{
    float3 position;  // プローブの位置からの向きと距離
    float inverseZ;   // 調べている面の軸に沿った距離の逆数（空は 0）
    bool valid;       // アトラスに描いてあるか
};

// 面の外の texel は、隣の面から読む
Probe LoadProbe(uint row, uint face, int2 texel)
{
    const int size = gTexelSplat.size;
    const float3 direction = CubeDirection((texel + 0.5) / size, face);
    Probe probe;
    probe.position = direction;
    probe.inverseZ = 0.0;
    probe.valid = true;

    if (all(texel >= 0) && all(texel < size))
    {
        const float depth = gProbeDepth[AtlasTexel(row, face, texel)];
        if (depth < 1.0)
        {
            probe.inverseZ = InverseZ(depth);
            probe.position = direction / probe.inverseZ;
        }
        return probe;
    }

    uint otherFace;
    const uint2 otherTexel = min(uint2(DirectionToCube(direction, otherFace) * size), size - 1);
    probe.valid = (gTexelSplat.faceMasks[row] >> otherFace) & 1;
    const float depth = probe.valid ? gProbeDepth[AtlasTexel(row, otherFace, otherTexel)] : 1.0;
    if (depth < 1.0)
    {
        probe.position = CubeDirection((otherTexel + 0.5) / size, otherFace) / InverseZ(depth);
        probe.inverseZ = 1.0 / max(dot(probe.position, CubeDirection(0.5, face)), 1e-4);
    }
    return probe;
}

// near と far（隣り合う 2 つ）の間で奥行きが途切れているか。両側の面をそれぞれ延ばして、どちらとも合わなければ途切れている
bool IsGap(float beforeNear, float near, float far, float afterFar)
{
    const float step = far - near;
    const float slopeNear = near - beforeNear;
    const float slopeFar = afterFar - far;
    const float error = min(abs(step - slopeNear), abs(step - slopeFar));
    return error > max(abs(slopeNear), abs(slopeFar)) * kSlopeTolerance + max(near, far) * kGap;
}

// 並んだ 3 つが 1 つの平らな面に乗っているか
bool IsFlat(Probe a, Probe b, Probe c)
{
    return a.valid && c.valid && min(a.inverseZ, c.inverseZ) > 0.0 && abs(a.inverseZ - 2.0 * b.inverseZ + c.inverseZ) < b.inverseZ * kFlatTolerance;
}

// 2 つの方向（面に沿ったベクトル）から求めた、プローブの側を向く法線
float3 SurfaceNormal(float3 position, float3 along, float3 across)
{
    const float3 normal = cross(along, across);
    return normalize(dot(normal, position) > 0.0 ? -normal : normal);
}

// offset の向きへ輪郭の太さだけ進む間に、奥へ落ちる縁があるか
bool IsNearOutline(uint row, uint face, int2 texel, int2 offset, Probe center)
{
    float before = LoadProbe(row, face, texel - offset).inverseZ;
    float current = center.inverseZ;
    Probe next = LoadProbe(row, face, texel + offset);
    for (uint i = 1; i <= gTexelSplat.outlineWidth && next.valid; ++i)
    {
        const Probe afterNext = LoadProbe(row, face, texel + offset * (i + 1));
        if (IsGap(before, current, next.inverseZ, afterNext.inverseZ))
        {
            // 手前の別の物に当たったのなら、輪郭はその物の側に付く
            return current > next.inverseZ;
        }
        before = current;
        current = next.inverseZ;
        next = afterNext;
    }
    return false;
}

// 足す段数。手前の物の縁は暗く、同じ物の稜線はプローブを向いている側を明るく、反対側を暗くする
float EdgeShift(uint row, uint face, int2 texel, Probe center, out bool isOutline)
{
    static const int2 kOffsets[4] = { int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1) };
    uint i;
    isOutline = false;
    for (i = 0; i < 4; ++i)
    {
        if (IsNearOutline(row, face, texel, kOffsets[i], center))
        {
            isOutline = true;
            return -gTexelSplat.outline;
        }
    }

    Probe near[4];
    Probe far[4];
    for (i = 0; i < 4; ++i)
    {
        near[i] = LoadProbe(row, face, texel + kOffsets[i]);
        far[i] = LoadProbe(row, face, texel + kOffsets[i] * 2);
    }

    bool isContinuous[4];
    for (i = 0; i < 4; ++i)
    {
        isContinuous[i] = near[i].valid && !IsGap(near[i ^ 1].inverseZ, center.inverseZ, near[i].inverseZ, far[i].inverseZ);
    }

    // 細い物では面の向きが決まらないので、稜線の両側がそれぞれ 3 つずつ平らに並ぶ所だけを見る
    const float3 toProbe = normalize(-center.position);
    for (i = 0; i < 4; ++i)
    {
        const uint side = i < 2 ? 2 : 0;
        if (!isContinuous[i] || !IsFlat(center, near[i ^ 1], far[i ^ 1]) || !IsFlat(near[side], center, near[side + 1]))
        {
            continue;
        }
        const Probe before = LoadProbe(row, face, texel + kOffsets[i] + kOffsets[side]);
        const Probe after = LoadProbe(row, face, texel + kOffsets[i] + kOffsets[side + 1]);
        if (!IsFlat(before, near[i], after) || !IsFlat(near[i], far[i], LoadProbe(row, face, texel + kOffsets[i] * 3)))
        {
            continue;
        }
        const float3 normal = SurfaceNormal(center.position, center.position - near[i ^ 1].position, near[side].position - near[side + 1].position);
        const float3 other = SurfaceNormal(near[i].position, far[i].position - near[i].position, before.position - after.position);
        if (dot(normal, other) < kCreaseCosine)
        {
            return dot(normal, toProbe) > dot(other, toProbe) ? gTexelSplat.highlight : -gTexelSplat.outline;
        }
    }
    return 0.0;
}

[numthreads(1, 1, 1)]
void Reset()
{
    gDrawArguments[0] = 0;
    gDrawArguments[1] = 1;
    gDrawArguments[2] = 0;
    gDrawArguments[3] = 0;
}

[numthreads(8, 8, 1)]
void Build(uint3 id : SV_DispatchThreadID)
{
    const uint size = gTexelSplat.size;
    if (any(id.xy >= size))
    {
        return;
    }
    const uint tile = gTexelSplat.tiles[id.z / 4][id.z % 4];
    const uint row = tile / 6;
    const uint face = tile % 6;
    const int2 texel = id.xy;

    // 空と何も無い所は、TexelSplatEye.PS がカメラの位置のプローブから描く
    const Probe center = LoadProbe(row, face, texel);
    if (center.inverseZ <= 0.0)
    {
        return;
    }
    const float4 clip = mul(float4(gTexelSplat.origins[row].xyz + center.position, 1.0), gView.viewProj);
    if (clip.w < -kViewMargin || any(abs(clip.xy) > clip.w * (1.0 + kViewMargin) + kViewMargin))
    {
        return;
    }

    uint sameDepth = 0;
    static const int2 kSides[4] = { int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1) };
    for (uint i = 0; i < 4; ++i)
    {
        const int2 side = texel + kSides[i];
        // 面の端の先は別の向きの四角形が続くので、広げない
        if (any(side < 0) || any(side >= (int)size))
        {
            sameDepth |= 1u << i;
            continue;
        }
        const float inverseZ = LoadProbe(row, face, side).inverseZ;
        if (abs(inverseZ - center.inverseZ) < max(inverseZ, center.inverseZ) * kSameDepth)
        {
            sameDepth |= 1u << i;
        }
    }

    bool isOutline;
    const float shift = EdgeShift(row, face, texel, center, isOutline);
    float3 color = Posterize(gProbeColor[AtlasTexel(row, face, id.xy)].rgb, shift);
    if (isOutline)
    {
        color = lerp(color, gTexelSplat.outlineColor.rgb, gTexelSplat.outlineColor.a);
    }

    uint first;
    InterlockedAdd(gDrawArguments[0], 6, first);
    const uint index = first / 6;
    if (index < gTexelSplat.capacity)
    {
        Splat splat;
        splat.id = id.x | (id.y << 9) | (face << 18) | (row << 21) | (sameDepth << 23);
        splat.z = 1.0 / center.inverseZ;
        splat.color = uint2(f32tof16(color.r) | (f32tof16(color.g) << 16), f32tof16(color.b));
        gSplats[index] = splat;
    }
}
