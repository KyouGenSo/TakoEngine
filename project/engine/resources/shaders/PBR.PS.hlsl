// PBR: 金属・粗さの材質。INSTANCED を定義すると、色をインスタンスごとの物に替えた版になる
#include "PBR.hlsli"

ConstantBuffer<PbrMaterial> gMaterial : register(b0);

float4 main(VertexShaderOutput input) : SV_TARGET
{
    PbrMaterial material = gMaterial;
#ifdef INSTANCED
    material.color = input.instanceColor;
#endif
    return ShadePbr(input, GetPbrSurface(input, material));
}
