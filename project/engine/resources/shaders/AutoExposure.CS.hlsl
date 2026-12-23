// 画面の明るさを測り、自動露出の値を目標へ近づける（AutoExposure.cpp が Measure → Adapt の順に流す）

// AutoExposure.cpp の Constants と一致させること
struct Parameters
{
    uint2 size;     // gTexture の画素の数
    float minEV;    // 露出の下限と上限
    float maxEV;
    float stepUp;   // 画面が明るくなったとき・暗くなったときに、このフレームで動かせる量（EV）
    float stepDown;
    uint reset;     // 0 でなければ、目標へすぐ合わせる
};

// 今の露出。まだ一度も測れていなければ valid が 0
struct Exposure
{
    float ev;
    uint valid;
};

ConstantBuffer<Parameters> gParam : register(b0);
Texture2D<float4> gTexture : register(t0);
RWStructuredBuffer<uint> gHistogram : register(u0);
RWStructuredBuffer<Exposure> gExposure : register(u1);

static const uint kBinCount = 64;
static const uint kGroupSize = 16;
static const uint kWeight = 16;        // 1 画素の重み。隣り合う 2 つの段へ分けて入れる
static const float kMinLog = -10.0;    // 測る明るさの範囲（2 の何乗か）
static const float kMaxLog = 6.0;
static const float kLowPercent = 0.1;  // 暗い側と明るい側の端を平均に入れない（小さな光源や影に引きずられない）
static const float kHighPercent = 0.9;
static const float kMiddleGray = 0.18; // 画面の平均をこの明るさにする

groupshared uint sBins[kBinCount];

// 縦横 1 つおきの画素の明るさを、段ごとに数える。ほぼ真っ黒の画素（何も描いていない所）は数えない
[numthreads(kGroupSize, kGroupSize, 1)]
void Measure(uint3 id : SV_DispatchThreadID, uint index : SV_GroupIndex)
{
    if (index < kBinCount)
    {
        sBins[index] = 0;
    }
    GroupMemoryBarrierWithGroupSync();

    uint2 pixel = id.xy * 2;
    if (all(pixel < gParam.size))
    {
        float luminance = dot(gTexture[pixel].rgb, float3(0.2126, 0.7152, 0.0722));
        if (luminance >= exp2(kMinLog))
        {
            float bin = saturate((log2(luminance) - kMinLog) / (kMaxLog - kMinLog)) * (kBinCount - 1);
            uint low = min((uint)bin, kBinCount - 2);
            uint highWeight = (uint)round((bin - low) * kWeight);
            InterlockedAdd(sBins[low], kWeight - highWeight);
            InterlockedAdd(sBins[low + 1], highWeight);
        }
    }

    GroupMemoryBarrierWithGroupSync();
    if (index < kBinCount && sBins[index] > 0)
    {
        InterlockedAdd(gHistogram[index], sBins[index]);
    }
}

// 数えた結果から目標の露出を決めて近づけ、次のフレームのために数を 0 に戻す
[numthreads(1, 1, 1)]
void Adapt()
{
    float total = 0.0;
    uint i;
    for (i = 0; i < kBinCount; i++)
    {
        total += gHistogram[i];
    }

    // 明るさの順に並べたときの kLowPercent〜kHighPercent に入る分だけを平均する
    float low = total * kLowPercent;
    float high = total * kHighPercent;
    float passed = 0.0;
    float sum = 0.0;
    float weight = 0.0;
    for (i = 0; i < kBinCount; i++)
    {
        float count = gHistogram[i];
        float inside = max(min(passed + count, high) - max(passed, low), 0.0);
        sum += inside * lerp(kMinLog, kMaxLog, i / (kBinCount - 1.0));
        weight += inside;
        passed += count;
        gHistogram[i] = 0;
    }

    Exposure exposure = gExposure[0];
    if (gParam.reset != 0)
    {
        exposure.valid = 0;
    }
    if (weight > 0.0)
    {
        float target = clamp(log2(kMiddleGray) - sum / weight, gParam.minEV, gParam.maxEV);
        exposure.ev = exposure.valid != 0 ? exposure.ev + clamp(target - exposure.ev, -gParam.stepUp, gParam.stepDown) : target;
        exposure.valid = 1;
    }
    else if (exposure.valid == 0)
    {
        exposure.ev = 0.0;
    }
    gExposure[0] = exposure;
}
