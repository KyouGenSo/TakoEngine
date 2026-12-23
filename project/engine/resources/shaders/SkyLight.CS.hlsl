// 空のキューブマップと反射の式から、SkyLight.hlsli の画像を作る（SkyLight.cpp が流す）
#include "Common.hlsli"
#include "Brdf.hlsli"

struct Parameters
{
    float roughness;
};

ConstantBuffer<Parameters> gParam : register(b0);

TextureCube<float4> gSource : register(t0);
RWTexture2DArray<float4> gOutput : register(u0); // キューブマップなら要素が面

static const uint kSampleCount = 1024;

// 面 face の uv（0〜1、左上が 0）が指す向き
float3 CubeDirection(float2 uv, uint face)
{
    float2 p = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    switch (face)
    {
    case 0:  return float3(1.0, p.y, -p.x);
    case 1:  return float3(-1.0, p.y, p.x);
    case 2:  return float3(p.x, 1.0, -p.y);
    case 3:  return float3(p.x, -1.0, p.y);
    case 4:  return float3(p.x, p.y, 1.0);
    default: return float3(-p.x, p.y, -1.0);
    }
}

// 書き込む画素の中心の向き
float3 OutputDirection(uint3 id)
{
    uint size, height, count;
    gOutput.GetDimensions(size, height, count);
    return normalize(CubeDirection((id.xy + 0.5) / size, id.z));
}

// 0〜1 の正方形に偏りなく散らばる点（Hammersley 点列）
float2 SamplePoint(uint i)
{
    return float2(i / (float)kSampleCount, reversebits(i) * 2.3283064365386963e-10);
}

// GGX の法線分布に従って選んだ、細かい面の向き（z が面の法線）
float3 SampleGGX(float2 xi, float alpha)
{
    float cosTheta2 = (1.0 - xi.y) / (1.0 + (alpha * alpha - 1.0) * xi.y);
    float sinTheta = sqrt(max(1.0 - cosTheta2, 0.0));
    float phi = 2.0 * kPi * xi.x;
    return float3(sinTheta * cos(phi), sinTheta * sin(phi), sqrt(cosTheta2));
}

// z が N を向く座標軸
float3x3 MakeFrame(float3 N)
{
    float3 T = normalize(cross(abs(N.y) < 0.99 ? float3(0.0, 1.0, 0.0) : float3(1.0, 0.0, 0.0), N));
    return float3x3(T, cross(N, T), N);
}

// 選ばれやすさ pdf の向き L の、空の明るさ。1 本が受け持つ広さに合う段を読むので、小さく明るい太陽でもざらつかない
float3 SampleSource(float3 L, float pdf)
{
    uint size, height;
    gSource.GetDimensions(size, height);
    // 1 本の立体角 1 / (本数 * pdf) と、1 画素の立体角 4π / (6 * size^2) の比。1 を足して、隣の 1 本と少し重ねる
    float level = 0.5 * log2(6.0 * size * size / (4.0 * kPi * kSampleCount * pdf)) + 1.0;
    return gSource.SampleLevel(gLinearClamp, L, max(level, 0.0)).rgb;
}

// gSource を gOutput の大きさに縮める
[numthreads(8, 8, 1)]
void Downsample(uint3 id : SV_DispatchThreadID)
{
    uint sourceSize, size, height, count;
    gSource.GetDimensions(sourceSize, height);
    gOutput.GetDimensions(size, height, count);
    // 線形補間の 1 回が 2x2 画素の平均になるので、縮める割合の半分の数ずつ並べて読む
    uint taps = max(sourceSize / (size * 2), 1);
    float3 sum = 0.0;
    for (uint y = 0; y < taps; y++)
    {
        for (uint x = 0; x < taps; x++)
        {
            float2 uv = (id.xy + (float2(x, y) + 0.5) / taps) / size;
            sum += gSource.SampleLevel(gLinearClamp, CubeDirection(uv, id.z), 0.0).rgb;
        }
    }
    gOutput[id] = float4(sum / (taps * taps), 1.0);
}

// 粗さ roughness の面を正面から見たときに映る空。斜めから見て伸びる分は入らない（Karis の split sum の 1 つ目の和）
[numthreads(8, 8, 1)]
void FilterSpecular(uint3 id : SV_DispatchThreadID)
{
    float3x3 frame = MakeFrame(OutputDirection(id));
    float alpha = gParam.roughness * gParam.roughness;
    float4 sum = 0.0;
    for (uint i = 0; i < kSampleCount; i++)
    {
        float3 H = SampleGGX(SamplePoint(i), alpha);
        float3 L = float3(2.0 * H.z * H.xy, 2.0 * H.z * H.z - 1.0);
        if (L.z > 0.0)
        {
            float pdf = DistributionGGX(H.z, alpha) / (4.0 * kPi);
            sum += float4(SampleSource(mul(L, frame), pdf), 1.0) * L.z;
        }
    }
    gOutput[id] = float4(sum.rgb / sum.w, 1.0);
}

// 法線の側の半球の空を、面に当たる角度の重み（cos）で平均する
[numthreads(8, 8, 1)]
void FilterDiffuse(uint3 id : SV_DispatchThreadID)
{
    float3x3 frame = MakeFrame(OutputDirection(id));
    float3 sum = 0.0;
    for (uint i = 0; i < kSampleCount; i++)
    {
        float2 xi = SamplePoint(i);
        float phi = 2.0 * kPi * xi.x;
        float3 L = float3(sqrt(xi.y) * cos(phi), sqrt(xi.y) * sin(phi), sqrt(1.0 - xi.y));
        sum += SampleSource(mul(L, frame), L.z / kPi);
    }
    gOutput[id] = float4(sum / kSampleCount, 1.0);
}

// gBrdfLut（Karis の split sum の 2 つ目の和）
[numthreads(8, 8, 1)]
void IntegrateBrdf(uint3 id : SV_DispatchThreadID)
{
    uint size, height, count;
    gOutput.GetDimensions(size, height, count);
    float NdotV = (id.x + 0.5) / size;
    float roughness = (id.y + 0.5) / size;
    float alpha = roughness * roughness;
    float3 V = float3(sqrt(1.0 - NdotV * NdotV), 0.0, NdotV);
    float2 sum = 0.0;
    for (uint i = 0; i < kSampleCount; i++)
    {
        float3 H = SampleGGX(SamplePoint(i), alpha);
        float VdotH = saturate(dot(V, H));
        float NdotL = 2.0 * VdotH * H.z - NdotV;
        if (NdotL > 0.0)
        {
            float visible = 4.0 * NdotL * VisibilitySmith(NdotL, NdotV, alpha / 2.0) * VdotH / H.z;
            float fresnel = pow(1.0 - VdotH, 5.0);
            sum += float2(1.0 - fresnel, fresnel) * visible;
        }
    }
    gOutput[id] = float4(sum / kSampleCount, 0.0, 0.0);
}
