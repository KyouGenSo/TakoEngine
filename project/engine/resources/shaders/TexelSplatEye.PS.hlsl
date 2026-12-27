// カメラの位置のプローブを画面全体に描く。空と、格子点からは見えない所がこの絵になる
#include "TexelSplatEye.hlsli"
#include "FullScreen.hlsli"

struct PixelShaderOutput
{
    float4 color : SV_TARGET0;
    float depth : SV_DEPTH;
};

static const float kPushBack = 0.99;     // 格子点の四角形が手前になるよう、1/z に掛けて奥へずらす
static const float kMaxDepth = 0.999999; // 空（1）と区別する

PixelShaderOutput main(VertexShaderOutput input)
{
    const EyeSurface eye = LoadEye(input.texCoord);
    const float4 color = gProbeColor[eye.atlasTexel];
    if (eye.isSky && all(color == 0.0))
    {
        // 何も描かれていない所は、クリアした色を残す
        discard;
    }

    PixelShaderOutput output;
    output.color = float4(Posterize(color.rgb, 0.0), 1.0);
    // 斜めの面は 1 texel の中でも奥行きが変わるので、傾きの分だけ余計にずらす
    output.depth = eye.isSky ? 1.0 : clamp(EyeDepth(eye, (eye.inverseZ - eye.slope * 2.0) * kPushBack), 0.0, kMaxDepth);
    return output;
}
