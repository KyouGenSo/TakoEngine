#pragma once
#include <cstdint>
#include <functional>
#include <optional>

#include "ColorFunc.h"
#include "GpuResource.h"
#include "RenderGraph.h"
#include "Renderer.h"
#include "Vector3.h"

namespace Tako {

  class DX12Basic;
  struct PostEffectFrame;

  /// <summary>
  /// 3D ピクセルアートの設定
  /// </summary>
  struct PixelArtSettings {
    uint32_t dotResolution     = 384;                         ///< キューブ 1 面の画素数。小さいほどドットが粗い（128〜512）
    uint32_t colorBands        = 32;                          ///< 明るさの段数
    float    outlineStrength   = 1.0f;                        ///< 輪郭を暗くする段数
    uint32_t outlineWidth      = 1;                           ///< 輪郭の太さ（ドットの数。0〜8）
    Color    outlineColor      = { 0.0f, 0.0f, 0.0f, 0.0f };  ///< 輪郭に混ぜる色。a は混ぜる割合
    float    highlightStrength = 1.0f;                        ///< 稜線を明るくする段数
    float    gridStep          = 1.0f;                        ///< 格子点の間隔（ワールドの長さ）
  };

  /// <summary>
  /// カメラに近い格子点を選び、変わったときに前の格子点から少しずつ切り替える。
  /// 点はマスの中心に置く（y = 0 の地面の上に来ると、地面が真横になって描けない）
  /// </summary>
  struct TAKO_API TexelProbeGrid {
    Vector3 origin{};                  ///< 今の格子点
    Vector3 previousOrigin{};          ///< 切り替える前の格子点
    float   fade             = 1.0f;   ///< 切り替えの進み（1 で終わり）
    bool    hasSwitched      = false;  ///< 今回の Update で origin が変わった
    bool    isStarted        = false;  ///< false なら、次の Update ですぐ合わせる

    /// <summary>
    /// カメラの位置から格子点を決める。カメラが速いほど、切り替えも速く進める
    /// </summary>
    void Update(const Vector3& eye, float deltaTime, float step);

    bool IsFading() const { return fade < 1.0f; }

  private: //メンバー変数
    Vector3 lastEye_{};
    float   speed_     = 0.0f;  ///< 均したカメラの速さ
  };

  /// <summary>
  /// 不透明の描画物をドットにして描く（texel splatting）。
  /// ワールドの格子点に固定した視点からキューブの 6 面へ描き、その 1 画素を 1 枚の四角形としてワールドに置く。
  /// カメラが動いても格子点が変わるまでドットは動かない。格子点から見えない所は、カメラの位置から描いた面で埋める。
  /// 使うフレームは、Request で設定を渡す（SkyBox などと同じく毎フレーム）
  /// </summary>
  class TAKO_API TexelSplatting {
  private: //定数
    static constexpr uint32_t kRowCount = 3;  ///< アトラスの行。0 はカメラの位置、1 と 2 は今と前の格子点が交代で使う

  private: //構造体
    struct Probe {
      Vector3  origin{};
      uint32_t faces    = 0;  ///< アトラスに origin から描いてある面（番号のビット）
    };

  public: //メンバー関数
    ~TexelSplatting();

    void Initialize(DX12Basic* dx12) { dx12_ = dx12; }

    /// <summary>
    /// このフレームをピクセルアートで描く。1 フレームに 2 回呼ぶと、後の設定になる
    /// </summary>
    void Request(const PixelArtSettings& settings);

    /// <summary>
    /// Request された設定を取り出す。描画の最初に 1 回呼ぶ
    /// </summary>
    /// <returns>ピクセルアートで描くか</returns>
    bool BeginFrame();

    /// <summary>
    /// filter に合う描画物をドットにして、今の描画先の色と深度へ描く
    /// </summary>
    void DrawOpaque(const PostEffectFrame& frame, const DrawFilter& filter);

    /// <summary>
    /// draw の描く物を、ドットに近い大きさの画素になる解像度で描き、ぼかさずに拡大して今の描画先へ重ねる。同じフレームの DrawOpaque の後に呼ぶ
    /// </summary>
    /// <param name="draw">渡された視点で、今の描画先へ描く処理</param>
    void DrawLowResolution(const PostEffectFrame& frame, const std::function<void(const Renderer::RenderView&)>& draw);

  private: //非公開関数
    /// <summary>
    /// アトラスと四角形の一覧を、設定の大きさで作る（同じ大きさなら何もしない）
    /// </summary>
    void EnsureResources();

    /// <summary>
    /// probes_[row] の faces の面を描く
    /// </summary>
    void DrawFaces(uint32_t row, uint32_t faces, const PostEffectFrame& frame, const DrawFilter& filter);

    /// <summary>
    /// アトラスと、このフレームの定数を渡す
    /// </summary>
    CommandContext::ShaderBinder BindProbes(CommandContext::ShaderBinder binder) const;

  private: //メンバー変数
    DX12Basic*                      dx12_      = nullptr;
    std::optional<PixelArtSettings> requested_;
    PixelArtSettings                settings_;
    D3D12_GPU_VIRTUAL_ADDRESS       constants_ = 0;        ///< このフレームの gTexelSplat

    //格子点
    TexelProbeGrid grid_;
    Probe          probes_[kRowCount];
    uint32_t       currentRow_        = 1;
    uint32_t       fadeFrame_         = 0;  ///< 切り替えてからのフレーム数

    //アトラス（横に 6 面、縦に kRowCount 行）
    uint32_t      size_          = 0;  ///< 作ってある 1 面の画素数
    RenderTexture atlasColor_;
    GpuResource   atlasDepth_;
    uint32_t      atlasDepthDsv_ = 0;
    uint32_t      atlasDepthSrv_ = 0;

    //四角形の一覧
    GpuResource splats_;
    uint32_t    splatsUav_        = 0;
    uint32_t    splatsSrv_        = 0;
    GpuResource drawArguments_;
    uint32_t    drawArgumentsUav_ = 0;

    //低解像度の深度
    uint32_t    lowWidth_    = 0;
    uint32_t    lowHeight_   = 0;
    GpuResource lowDepth_;
    uint32_t    lowDepthDsv_ = 0;
  };

#ifdef _DEBUG
  /// <summary>
  /// 格子点の選び方と切り替え、キューブの面の向きを assert で確かめる。Debug の起動時に 1 回呼ぶ
  /// </summary>
  TAKO_API void RunTexelSplattingSelfTest();
#endif

} // namespace Tako
