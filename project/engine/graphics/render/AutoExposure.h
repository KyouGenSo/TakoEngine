#pragma once
#include <cstdint>

#include "GpuResource.h"
#include "RenderEvent.h"

namespace Tako {

  class DX12Basic;
  struct RenderTexture;

  /// <summary>
  /// 画面の明るさをヒストグラムで測り、平均が中間の灰色になる露出へ少しずつ近づける（UE の Auto Exposure の Histogram に相当）。
  /// 値は GPU の中だけにあり、ToneMap.PS.hlsl が読む
  /// </summary>
  class TAKO_API AutoExposure {
  public: //メンバー関数
    ~AutoExposure();

    void Initialize(DX12Basic* dx12);

    /// <summary>
    /// 本編のシーンの色を測って、露出を更新する。毎フレーム、ポストエフェクトの前に呼ぶ
    /// </summary>
    void Update(const AutoExposureSettings& settings, RenderTexture& sceneColor);

    /// <summary>
    /// 次の Update で、少しずつではなくすぐ目標へ合わせる
    /// </summary>
    void Reset() { isReset_ = true; }

    //============================================================
    //Getter
    //============================================================
    uint32_t GetSrvIndex() const { return exposureSrv_; }

  private: //メンバー変数
    DX12Basic*  dx12_         = nullptr;
    GpuResource histogram_;
    GpuResource exposure_;
    uint32_t    histogramUav_ = 0;
    uint32_t    exposureUav_  = 0;
    uint32_t    exposureSrv_  = 0;
    bool        isReset_      = true;
  };

} // namespace Tako
