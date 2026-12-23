#ifndef TAKO_LIGHT_HLSLI
#define TAKO_LIGHT_HLSLI

// ライトの定数（Light.h の同じ名前の構造体と一致させること）
struct DirectionalLight
{
    float4 color;
    float3 direction;
    int lightType; // 0: Lambert、1: half-Lambert
    float intensity;
};

struct PointLight
{
    float4 color;
    float3 position;
    float intensity;
    float radius;
    float decay;
    int enable;
    int shadowSlice; // gShadowConstants.slices の番号（6 面の先頭）。負なら影なし
    int inverseSquare; // 0 でなければ、距離の 2 乗に反比例して減衰する（decay は使わない）
};

struct SpotLight
{
    float4 color;
    float3 position;
    float intensity;
    float3 direction;
    float radius;
    float decay;
    float cosAngle;
    int enable;
    int shadowSlice; // gShadowConstants.slices の番号。負なら影なし
    int inverseSquare; // 0 でなければ、距離の 2 乗に反比例して減衰する（decay は使わない）
};

cbuffer LightConstants : register(b3)
{
    int gNumPointLights;
    int gNumSpotLights;
};

ConstantBuffer<DirectionalLight> gDirectionalLight : register(b1);
StructuredBuffer<PointLight> gPointLights : register(t1);
StructuredBuffer<SpotLight> gSpotLight : register(t2);

// 距離による減衰（radius で 0 になる）。逆 2 乗の式は UE4 と同じ（Karis 2013）で、分母の 1 は光源のすぐ近くで明るくなりすぎないようにする
float DistanceAttenuation(float distance, float radius, float decay, int inverseSquare)
{
    if (inverseSquare != 0)
    {
        float ratio = distance / radius;
        float window = saturate(1.0 - ratio * ratio * ratio * ratio);
        return window * window / (distance * distance + 1.0);
    }
    return pow(saturate(-distance / radius + 1.0), decay);
}

float PointLightAttenuation(PointLight light, float3 worldPos)
{
    return DistanceAttenuation(length(light.position - worldPos), light.radius, light.decay, light.inverseSquare);
}

// 距離による減衰に、円錐の縁（cosAngle）へ向けての減衰を掛けた値
float SpotLightAttenuation(SpotLight light, float3 worldPos)
{
    float3 toSurface = worldPos - light.position;
    float distance = length(toSurface);
    float cosAngle = dot(toSurface / max(distance, 0.0001), light.direction);
    float cone = saturate((cosAngle - light.cosAngle) / (1.0 - light.cosAngle));
    return DistanceAttenuation(distance, light.radius, light.decay, light.inverseSquare) * cone;
}

#endif
