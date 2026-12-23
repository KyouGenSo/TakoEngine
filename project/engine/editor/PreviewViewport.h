#pragma once

#ifdef TAKO_EDITOR

#include <cstdint>
#include <d3d12.h>
#include <wrl.h>

#include "Vector2.h"
#include "Vector4.h"
#include "GpuResource.h"
#include "RenderGraph.h"

namespace Tako {

  class Camera;
  class DX12Basic;
  class PostProcessStack;

  /// <summary>
  /// エディタプレビュー用オフスクリーン描画先一式（カラーRT/深度/RTV/DSV/SRV）と ImGui 表示ヘルパ
  /// </summary>
  class TAKO_API PreviewViewport {
  public: //メンバー関数
    PreviewViewport() = default;
    ~PreviewViewport();

    /// <summary>
    /// RT/深度/各ディスクリプタを生成する（生成済みなら no-op）
    /// </summary>
    /// <param name="debugName">リソース名の接頭辞（"RT"/"Depth" を付加）</param>
    void Initialize(const wchar_t* debugName, uint32_t width = 1280, uint32_t height = 720, const Vector4& clearColor = { 0.10f, 0.10f, 0.12f, 1.0f });

    /// <summary>
    /// GPU リソースとディスクリプタを解放する（Renderer の Finalize 後でも安全）
    /// </summary>
    void Finalize();

    /// <summary>
    /// 描画先（リニアの HDR の一時 RT）を借りて RENDER_TARGET へ遷移し、OM 設定・クリア・RT サイズのビューポート/シザー設定を行う
    /// </summary>
    void BeginPass();

    /// <summary>
    /// BeginPass〜EndPass の間に呼ぶ。ここまで描いた画面を写し、以降の描画物へ gOpaqueTexture として渡す（EndPass で外す）
    /// </summary>
    void CaptureOpaqueTexture();

    /// <summary>
    /// BeginPass〜EndPass の間に呼ぶ。ここまで描いた深度を写し、以降の描画物へ gDepthTexture として渡す（EndPass で外す）
    /// </summary>
    void CaptureDepthTexture();

    /// <summary>
    /// stack があれば掛け、トーンマップ（本編の設定）してプレビューの RT へ書き、ImGui がサンプルするため PIXEL_SHADER_RESOURCE へ遷移する。
    /// RT/ビューポートの復帰は後段パスに任せる
    /// </summary>
    /// <param name="stack">掛けるポストエフェクト（nullptr ならトーンマップだけ）</param>
    /// <param name="camera">プレビューのカメラ（深度を読むエフェクトが使う）</param>
    /// <param name="autoExposureSrv">本編と同じ自動露出を掛けるなら RenderPipeline::GetAutoExposureSrv の値</param>
    void EndPass(const PostProcessStack* stack = nullptr, const Camera* camera = nullptr, uint32_t autoExposureSrv = 0);

    /// <summary>
    /// 現在の ImGui ウィンドウ残り領域へアスペクト維持レターボックスで中央配置描画する。
    /// 画像は左/右/中ボタンを受けるアイテムとして置くため、直後の IsItemHovered/IsItemActive で操作を判定できる
    /// </summary>
    /// <param name="isInteractive">false ならマウスを受けない画像として置く（上に重ねた物にクリックを渡すとき）</param>
    void DrawImGuiImage(bool isInteractive = true) const;

    //============================================================
    //Getter
    //============================================================
    bool IsInitialized() const { return static_cast<bool>(color_.resource); }
    float GetAspect() const { return static_cast<float>(width_) / static_cast<float>(height_); }
    Vector2 GetSize() const { return { static_cast<float>(width_), static_cast<float>(height_) }; }
    GpuResource& GetDepthResource() { return depthBuffer_; }
    uint32_t GetDepthSrvIndex() const { return depthSrvIndex_; }

  private: //メンバー変数
    DX12Basic*                  dx12_          = nullptr;  ///< Finalize 時に使う（Renderer より後に破棄され得るため生成時に保持）
    RenderTexture               color_;                    ///< ImGui に表示する RT
    RenderTexture*              sceneTarget_   = nullptr;  ///< BeginPass〜EndPass の描画先（トーンマップ前の一時 RT）
    RenderTexture*              opaqueTexture_ = nullptr;  ///< CaptureOpaqueTexture で写した一時 RT（EndPass で返す）
    RenderTexture*              depthTexture_  = nullptr;  ///< CaptureDepthTexture で写した一時 RT（EndPass で返す）
    GpuResource                 depthBuffer_;
    D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle_{};
    uint32_t                    dsvIndex_      = 0;
    uint32_t                    depthSrvIndex_ = 0;        ///< デカールが深度を読むための SRV
    uint32_t                    width_         = 0;
    uint32_t                    height_        = 0;
    Vector4                     clearColor_{};
  };

} // namespace Tako

#endif // TAKO_EDITOR
