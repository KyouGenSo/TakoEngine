// シャドウマップ生成用頂点シェーダー

struct VertexInput
{
    float4 position : POSITION0;
};

struct VertexOutput
{
    float4 position : SV_POSITION;
    float depth : TEXCOORD0;
};

// ワールド変換行列
cbuffer gTransformationMatrix : register(b0)
{
    float4x4 World;
    float4x4 WorldIT;
};

// 影の視点 1 つぶん（ShadowRenderer::ShadowCasterConstants と一致させること）
cbuffer gShadowCaster : register(b4)
{
    float4x4 lightViewProj;
};

VertexOutput main(VertexInput input)
{
    VertexOutput output;
    
    // ワールド座標に変換
    float4 worldPos = mul(input.position, World);
    
    // near 面より手前の面も切られず、画素ごとに深度 0 で描かれる（深度クリップが無効）。平行光源の範囲よりライト側にある物も影を落とす
    output.position = mul(worldPos, lightViewProj);
    
    // 深度値をテクスチャ座標として出力（デバッグ用）
    output.depth = output.position.z / output.position.w;

    return output;
}