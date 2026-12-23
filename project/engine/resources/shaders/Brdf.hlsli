#ifndef TAKO_BRDF_HLSLI
#define TAKO_BRDF_HLSLI

// 金属・粗さの材質の反射の式。Brian Karis「Real Shading in Unreal Engine 4」（SIGGRAPH 2013）の GGX・Smith・Schlick
// ライトの強さは「白い面が intensity の明るさになる」決まりなので、どの式も π を掛けた形にする（拡散は面の色そのまま）

static const float kPi = 3.14159265359;

// 粗さの下限。0 ではハイライトが点になって見えなくなる
static const float kMinRoughness = 0.045;

// GGX の法線分布に π を掛けた値。alpha は粗さの 2 乗
float DistributionGGX(float NdotH, float alpha)
{
    float a2 = alpha * alpha;
    float d = NdotH * NdotH * (a2 - 1.0) + 1.0;
    return a2 / (d * d);
}

// 細かい凹凸の遮蔽（Smith の Schlick 近似）を 4 * NdotL * NdotV で割った値
// k は直接光なら (粗さ + 1)^2 / 8、空の光なら alpha / 2
float VisibilitySmith(float NdotL, float NdotV, float k)
{
    return 0.25 / ((NdotL * (1.0 - k) + k) * (NdotV * (1.0 - k) + k));
}

// 斜めから見るほど強くなる反射の割合。f0 は正面から見たときの値
float3 FresnelSchlick(float VdotH, float3 f0)
{
    return f0 + (1.0 - f0) * pow(saturate(1.0 - VdotH), 5.0);
}

#endif
