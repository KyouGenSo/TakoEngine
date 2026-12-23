#pragma once
#include <cstdint>
#include <d3d12.h>
#include <vector>

#include "GpuResource.h"
#include "Matrix4x4.h"
#include "Vector3.h"

namespace Tako {

  class DX12Basic;

  /// <summary>
  /// 空（キューブマップ）から届く光（UE の Sky Light に相当）。粗さごとにぼかした反射用と拡散用の画像を GPU で作り、シェーダー（SkyLight.hlsli）へ渡す。
  /// 画像は、空の光を読むシェーダーで初めて描くときに作り、空が変わったときだけ作り直す
  /// </summary>
  class TAKO_API SkyLight {
  private: //構造体
    /// <summary>
    /// SkyLight.hlsli の SkyLightConstants と一致させること
    /// </summary>
    struct Constants {
      Matrix4x4 worldToSky;
      float     intensity;
      float     maxMip;
      float     padding[2];
    };

  public: //メンバー関数
    explicit SkyLight(DX12Basic* dx12) : dx12_(dx12) {}

    ~SkyLight();

    /// <summary>
    /// 空が無い状態に戻す。描画物を登録する前に毎フレーム呼ぶ（空は描画物と同じく Draw で登録する）
    /// </summary>
    void BeginFrame();

    /// <summary>
    /// 現在のパイプラインのシェーダーが空の光を読むなら、値と画像を渡す
    /// </summary>
    void Bind();

    //============================================================
    //Setter
    //============================================================
    /// <summary>
    /// このフレームの空を登録する（後に登録した物が勝つ）
    /// </summary>
    /// <param name="cubemap">TextureManager で読んだキューブマップの SRV インデックス</param>
    /// <param name="rotate">空を回している角度（ラジアン）</param>
    /// <param name="intensity">1 なら、白い面が見えている空と同じ明るさになる</param>
    void SetSky(uint32_t cubemap, const Vector3& rotate, float intensity);

  private: //非公開関数
    /// <summary>
    /// シェーダーへ渡す画像を作る。空によらない gBrdfLut は、ここで中身も作る
    /// </summary>
    void CreateTextures();

    /// <summary>
    /// 登録された空から、反射用と拡散用の画像を作る
    /// </summary>
    void BakeSky();

    /// <summary>
    /// SkyLight.CS.hlsl の entry で、size x size の画像を slices 枚書く
    /// </summary>
    /// <param name="source">gSource の SRV（読まない entry なら 0）</param>
    /// <param name="output">gOutput の UAV</param>
    void Dispatch(const wchar_t* entry, uint32_t source, uint32_t output, uint32_t size, uint32_t slices, float roughness = 0.0f);

    /// <summary>
    /// このフレームの間だけ使う、mip の段に書く UAV を作る
    /// </summary>
    uint32_t MakeOutputView(const GpuResource& texture, uint32_t mip);

    /// <summary>
    /// このフレームの間だけ使う、mip から mipLevels 段を読むキューブマップの SRV を作る
    /// </summary>
    uint32_t MakeCubeView(const GpuResource& texture, uint32_t mip, uint32_t mipLevels);

  private: //メンバー変数
    DX12Basic* dx12_;

    //このフレームの空
    Constants constants_{};
    uint32_t  cubemap_   = 0;

    //シェーダーへ渡す画像
    GpuResource specularMap_;
    GpuResource diffuseMap_;
    GpuResource brdfLut_;
    uint32_t    specularMapSrv_ = 0;
    uint32_t    diffuseMapSrv_  = 0;
    uint32_t    brdfLutSrv_     = 0;

    //今の画像の元になった空
    uint32_t bakedCubemap_ = 0;
    uint32_t bakedVersion_ = 0;  ///< TextureManager::GetVersion の値

    std::vector<uint32_t> frameViews_;  ///< このフレームの間だけ使う SRV と UAV。GPU が使い終えた次のフレームの頭で返す
  };

} // namespace Tako
