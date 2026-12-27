// 1/scale の画面を、ぼかさずに拡大する（乗算済み α で重ねる）
#include "FullScreen.hlsli"

struct Parameters
{
    uint scale;
};

ConstantBuffer<Parameters> gParam : register(b0);
Texture2D<float4> gTexture : register(t0);

float4 main(VertexShaderOutput input) : SV_TARGET
{
    return gTexture[uint2(input.position.xy) / gParam.scale];
}
