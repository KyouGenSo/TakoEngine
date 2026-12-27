#include "SkyBox.hlsli"
#include "View.hlsli"

struct VertexShaderInput
{
    float4 position : POSITION;
};

struct TransformationMatrix
{
    float4x4 World;
};

ConstantBuffer<TransformationMatrix> gTransformationMatrix : register(b0);
ConstantBuffer<View> gView : register(b1);

VertexShaderOutput main(VertexShaderInput input)
{
    VertexShaderOutput output;
    // 箱の中心をカメラに合わせ、カメラが動いても空がずれないようにする
    float3 worldPos = mul(input.position, gTransformationMatrix.World).xyz + gView.worldPos;
    output.position = mul(float4(worldPos, 1.0), gView.viewProj).xyww;
    output.texcoord = input.position.xyz;
    return output;
}