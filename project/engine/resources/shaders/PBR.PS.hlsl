// PBR: 金属・粗さの材質。INSTANCED を定義すると、色をインスタンスごとの物に替えた版になる
#ifdef INSTANCED
#include "Object3dInstanced.hlsli"
#else
#include "Object3d.hlsli"
#endif
#include "View.hlsli"
#include "Common.hlsli"
#include "Light.hlsli"
#include "Shadow.hlsli"
#include "SkyLight.hlsli"
#include "Brdf.hlsli"

// ModelStruct.h の MaterialConstants と一致させること
struct Material
{
    float4 color;            // 面の色。gTexture に掛ける
    int enableLighting;
    float4x4 uvTransform;
    float4 paddingLit;       // Lit だけが使う値
    float metallic;          // 1 なら金属。gOrmTexture の b に掛ける
    float roughness;         // 0 で鏡、1 で一番粗い。gOrmTexture の g に掛ける
    float normalScale;       // 法線マップの凹凸の強さ
    float occlusionStrength; // gOrmTexture の r を使う割合
    float3 emissiveColor;    // gEmissiveTexture に掛ける
    float emissiveIntensity;
};

ConstantBuffer<Material> gMaterial : register(b0);
ConstantBuffer<View> gView : register(b2);

Texture2D<float4> gTexture : register(t0);
Texture2D<float4> gNormalTexture : register(t7); // 緑が上を向く形（OpenGL・glTF）
Texture2D<float4> gOrmTexture : register(t8);    // r: AO、g: 粗さ、b: 金属
Texture2D<float4> gEmissiveTexture : register(t9);

static const float kDielectricF0 = 0.04;  // 金属でない物の、正面からの反射の割合
static const float kFloat16Max = 65504.0;

// 画素の面の値。どのライトでも同じ物
struct Surface
{
    float3 Ng;           // 頂点の法線
    float3 N;            // 法線マップを掛けた法線
    float3 V;            // カメラへの向き
    float NdotV;
    float3 diffuse;      // 拡散反射の色（金属なら黒）
    float3 f0;           // 正面から見たときの鏡面反射の色
    float roughness;
    float3 multiScatter; // 鏡面反射に掛ける、細かい凹凸の間で 2 回以上跳ねて出てくる分。無いと、粗い金属が暗くなる
};

// 法線マップを掛けた法線。接線は頂点に持たず、隣の画素との位置と UV の差から作る
float3 PerturbNormal(float3 Ng, float3 worldPos, float2 uv)
{
    // 8 bit の 128 がちょうど 0 になる式。z は xy から作るので、2 チャンネルの圧縮（BC5）も使える
    float2 xy = (gNormalTexture.Sample(gLinearWrap, uv).xy * 255.0 - 128.0) / 127.0;
    float z = sqrt(max(1.0 - dot(xy, xy), 0.0001));
    xy *= gMaterial.normalScale;

    // T は面に沿って u が増える向き、B は v が増える向き。dot(T, dp1) が duv1.x、dot(T, dp2) が duv2.x に比例する条件から求まる
    float3 dp1 = ddx(worldPos);
    float3 dp2 = ddy(worldPos);
    float2 duv1 = ddx(uv);
    float2 duv2 = ddy(uv);
    float3 dp2perp = cross(dp2, Ng);
    float3 dp1perp = cross(Ng, dp1);
    float orientation = dot(dp1, dp2perp) < 0.0 ? -1.0 : 1.0;
    float3 T = (dp2perp * duv1.x + dp1perp * duv2.x) * orientation;
    float3 B = (dp2perp * duv1.y + dp1perp * duv2.y) * orientation;
    // UV が無いモデルでは T も B も 0 になり、元の法線がそのまま返る
    T *= rsqrt(max(dot(T, T), 1e-36));
    B *= rsqrt(max(dot(B, B), 1e-36));

    // v は画像の下へ増えるので、上を向く緑には B の逆を掛ける
    return normalize(T * xy.x - B * xy.y + Ng * z);
}

// 法線マップで光の方へ傾いた画素を、元の面が光に背を向ける所へ向けて暗くする割合。傾いていなければ 1
// （Chiang ほか「Taming the Shadow Terminator」SIGGRAPH 2019 の式 1 と 2）
float BumpShadow(Surface surface, float3 L, float NdotL)
{
    float g = saturate(dot(surface.Ng, L) / max(NdotL * dot(surface.Ng, surface.N), 0.0001));
    return ((1.0 - g) * g + 1.0) * g;
}

// ライト 1 つの光が面で反射して、カメラへ届く分。L は面からライトへの向き、radiance は減衰と影まで掛けた光
float3 ShadeLight(Surface surface, float3 L, float3 radiance)
{
    float NdotL = dot(surface.N, L);
    if (NdotL <= 0.0)
    {
        return 0.0;
    }
    float3 H = normalize(surface.V + L);
    float k = (surface.roughness + 1.0) * (surface.roughness + 1.0) / 8.0;
    float3 specular = DistributionGGX(saturate(dot(surface.N, H)), surface.roughness * surface.roughness)
                    * VisibilitySmith(NdotL, surface.NdotV, k)
                    * FresnelSchlick(dot(surface.V, H), surface.f0) * surface.multiScatter;
    return (surface.diffuse + specular) * radiance * (NdotL * BumpShadow(surface, L, NdotL));
}

// 空の光が面で反射して、カメラへ届く分。reflectance は鏡面反射で返る割合、ao は遮られていない割合
float3 ShadeSkyLight(Surface surface, float3 reflectance, float ao)
{
    float alpha = surface.roughness * surface.roughness;
    // 粗い面で一番強く返る向きは、鏡の向きより法線に寄る（Filament の近似）
    float3 R = lerp(reflect(-surface.V, surface.N), surface.N, alpha * alpha);
    // 鏡面反射は狭い範囲しか見ないので、滑らかな面ほど AO を弱める（Lagarde ほか「Moving Frostbite to PBR」の式）
    float specularAo = saturate(pow(surface.NdotV + ao, exp2(-16.0 * alpha - 1.0)) - 1.0 + ao);
    return SampleSkyDiffuse(surface.N) * surface.diffuse * (1.0 - reflectance) * ao
         + SampleSkySpecular(R, surface.roughness) * reflectance * surface.multiScatter * specularAo;
}

float4 main(VertexShaderOutput input) : SV_TARGET
{
    float2 uv = mul(float4(input.texcoord, 0.0, 1.0), gMaterial.uvTransform).xy;
#ifdef INSTANCED
    float4 baseColor = gTexture.Sample(gLinearWrap, uv) * input.instanceColor;
#else
    float4 baseColor = gTexture.Sample(gLinearWrap, uv) * gMaterial.color;
#endif
    float3 color = baseColor.rgb;

    if (gMaterial.enableLighting != 0)
    {
        float3 orm = gOrmTexture.Sample(gLinearWrap, uv).rgb;
        float metallic = saturate(gMaterial.metallic * orm.b);

        Surface surface;
        surface.Ng = normalize(input.normal);
        surface.N = PerturbNormal(surface.Ng, input.worldPos, uv);
        surface.V = normalize(gView.worldPos - input.worldPos);
        surface.NdotV = saturate(abs(dot(surface.N, surface.V)) + 0.00001);
        surface.diffuse = baseColor.rgb * (1.0 - metallic);
        surface.f0 = lerp(kDielectricF0, baseColor.rgb, metallic);
        surface.roughness = clamp(gMaterial.roughness * orm.g, kMinRoughness, 1.0);
        float2 brdf = gBrdfLut.SampleLevel(gLinearClamp, float2(surface.NdotV, surface.roughness), 0.0);
        surface.multiScatter = 1.0 + surface.f0 * (1.0 / (brdf.x + brdf.y) - 1.0);

        float shadow = DirectionalShadow(input.worldPos, surface.Ng, gDirectionalLight.direction);
        color = ShadeLight(surface, -gDirectionalLight.direction, gDirectionalLight.color.rgb * (gDirectionalLight.intensity * shadow));

        for (int i = 0; i < gNumPointLights; i++)
        {
            PointLight light = gPointLights[i];
            float attenuation = light.enable != 0 ? PointLightAttenuation(light, input.worldPos) : 0.0;
            if (attenuation > 0.0)
            {
                attenuation *= PointShadow(light.shadowSlice, light.position, input.worldPos, surface.Ng);
                color += ShadeLight(surface, normalize(light.position - input.worldPos), light.color.rgb * (light.intensity * attenuation));
            }
        }

        for (int j = 0; j < gNumSpotLights; j++)
        {
            SpotLight light = gSpotLight[j];
            float attenuation = light.enable != 0 ? SpotLightAttenuation(light, input.worldPos) : 0.0;
            if (attenuation > 0.0)
            {
                attenuation *= SpotShadow(light.shadowSlice, light.position, input.worldPos, surface.Ng);
                color += ShadeLight(surface, normalize(light.position - input.worldPos), light.color.rgb * (light.intensity * attenuation));
            }
        }

        if (gSkyIntensity > 0.0)
        {
            float ao = lerp(1.0, orm.r, gMaterial.occlusionStrength);
            color += ShadeSkyLight(surface, surface.f0 * brdf.x + brdf.y, ao);
        }

        color *= ShadowCascadeDebugTint(input.worldPos);
    }

    color += gEmissiveTexture.Sample(gLinearWrap, uv).rgb * gMaterial.emissiveColor * gMaterial.emissiveIntensity;

    // 滑らかな面に映るライトの芯は FP16 に入らない明るさになる。無限大のままだと、ぼかすエフェクトで画面に広がる
    return float4(min(color, kFloat16Max), baseColor.a);
}
