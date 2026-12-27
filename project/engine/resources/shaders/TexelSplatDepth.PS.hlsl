// 半透明を描く 1/scale の画面の深度を作る。
// ドットの四角形は面に沿わず、地面のすぐ上の水面などを突き抜けるので、面の深度はカメラの位置のプローブから取る
#include "TexelSplatEye.hlsli"
#include "FullScreen.hlsli"

struct Parameters
{
    uint scale;
};

ConstantBuffer<Parameters> gParam : register(b2);
Texture2D<float> gSceneDepth : register(t2);

float main(VertexShaderOutput input) : SV_DEPTH
{
    // ドットの真ん中の画素で比べる
    uint2 size;
    gSceneDepth.GetDimensions(size.x, size.y);
    const uint2 pixel = min(uint2(input.position.xy) * gParam.scale + gParam.scale / 2, size - 1);
    const float sceneDepth = gSceneDepth[pixel];
    const EyeSurface eye = LoadEye((pixel + 0.5) / size);

    // 四角形の厚みより手前にあれば、プローブに写らない物（マスク付きの描画物や、輪郭のドット）
    const bool isOther = eye.isSky || sceneDepth < EyeDepth(eye, eye.inverseZ * 1.02 + eye.slope * 2.0);
    return isOther ? sceneDepth : EyeDepth(eye, eye.inverseZ);
}
