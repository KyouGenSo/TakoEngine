#pragma once
#include <cstdint>
#include <d3d12.h>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "CommandContext.h"
#include "DrawList.h"
#include "Frustum.h"
#include "Light.h"
#include "Matrix4x4.h"
#include "ShaderAsset.h"
#include "SkyLight.h"
#include "Vector2.h"

namespace Tako {

  class Camera;
  class DX12Basic;

  /// <summary>
  /// 描画物の登録を受け付け、シェーダーのパスごとに並べ替えて描く。視点・ライト・シャドウなど描画物に共通の値も渡す
  /// </summary>
  class TAKO_API Renderer {
  private: // シングルトン設定
    static std::unique_ptr<Renderer> instance_;

    struct Token {};  ///< 外部からの直接生成を防ぐ生成キー
    ~Renderer() = default;
    Renderer(Renderer&) = delete;
    Renderer& operator=(Renderer&) = delete;

    friend struct std::default_delete<Renderer>;

  public:
    explicit Renderer(Token) {}

  public: //定数
    /// SetDefaultModelShader で選べる名前。モデルのマテリアルの値は MaterialConstants の並びなので、それを読むシェーダーだけにする
    static constexpr const char* kModelShaderNames[] = { "Lit", "PBR" };

  public: //構造体
    /// <summary>
    /// 視点ごとの定数（View.hlsli と一致させること）
    /// </summary>
    struct ViewConstants {
      Matrix4x4 viewProjection;
      Vector3   worldPosition;
      float     time;                   ///< ゲーム開始からの秒数（FrameTimer::GetGameTime）
      Matrix4x4 viewProjectionInverse;
      Matrix4x4 projectionInverse;
      Vector2   screenSize;             ///< 描画先の画素数
      Vector2   padding;
    };

    /// <summary>
    /// 描画に使う視点。定数はそのフレームのアップロード領域にある
    /// </summary>
    struct RenderView {
      D3D12_GPU_VIRTUAL_ADDRESS constants = 0;        ///< gView
      Vector3                   position{};           ///< 半透明の並べ替えに使うカメラ位置
      const Light*              light     = nullptr;  ///< この視点だけのライト（nullptr なら本編のライト）。指定すると本編の影は受けない
      Frustum                   frustum{};            ///< 視点の範囲。境界球がこの外にある描画物は描かない（面が 0 枚なら全部描く）
      ViewConstants             values{};             ///< constants に書いた値（一部だけ変えた視点を作るときの元）
    };

    /// <summary>
    /// RenderList が描く順に並べた描画物のうち、同じ maskId が続く区間
    /// </summary>
    struct MaskRun {
      uint32_t maskId = 0;  ///< 0 ならマスク無し
      uint32_t first  = 0;  ///< DrawFilter::first・count に渡す値
      uint32_t count  = 0;
    };

  private: //構造体
    struct SortEntry {
      int32_t  queue;
      int32_t  sortingOrder;
      float    depthKey;  ///< 小さいほど先（奥から手前の並べ替えでは距離の符号を反転して入れる）
      uint32_t index;
    };

  public: //メンバー関数
    static Renderer* GetInstance();

    /// <summary>
    /// 組み込みのシェーダーとライトを用意する。モデルの読み込みより前に呼ぶ
    /// </summary>
    void Initialize(DX12Basic* dx12);

    void Finalize();

    /// <summary>
    /// 本編カメラの視点とライトを更新する
    /// </summary>
    void Update();

    /// <summary>
    /// 前フレームの登録を捨てる
    /// </summary>
    void BeginFrame();

    /// <summary>
    /// 以降の Submit の登録先を切り替える
    /// </summary>
    void BeginSubmit(DrawList& list) { current_ = &list; }

    void EndSubmit() { current_ = nullptr; }

    /// <summary>
    /// 描画物を現在の登録先へ積む
    /// </summary>
    void Submit(const DrawItem& item);

    /// <summary>
    /// 影を落とす描画物を、影の視点（カスケード・スポットライト・点光源の面）ごとにシャドウマップへ描く。終わると呼び出し前の描画先へ戻る
    /// </summary>
    void RenderShadows(const DrawList& list);

    /// <summary>
    /// filter に合い、view の範囲に掛かる描画物を、描画キュー・sortingOrder・奥行きの順に並べて現在の描画先へ描く
    /// </summary>
    void RenderList(const DrawList& list, const RenderView& view, const DrawFilter& filter = {});

    /// <summary>
    /// RenderList が描く順に並べ、maskIds に含まれる maskId が続く区間と、それ以外（maskId 0 として扱う）の区間に分ける
    /// </summary>
    std::vector<MaskRun> GetMaskRuns(const DrawList& list, const RenderView& view, const DrawFilter& filter, std::span<const uint32_t> maskIds);

    /// <summary>
    /// filter に合う描画物が 1 つでもあるか（view の範囲は見ない）
    /// </summary>
    bool AnyMatches(const DrawList& list, const DrawFilter& filter) const;

    /// <summary>
    /// filter に合う描画物のシェーダー（Forward の全パスの PS）のどれかが name のリソースを宣言しているか
    /// </summary>
    bool AnyDeclares(const DrawList& list, const DrawFilter& filter, const char* name) const;

    /// <summary>
    /// submit 内で登録した描画物だけを、その場で指定の視点で描く（エディタのプレビュー用）
    /// </summary>
    void RenderImmediate(const RenderView& view, const std::function<void()>& submit);

    /// <summary>
    /// カメラの視点定数をこのフレームのアップロード領域に書き、カリング用の範囲を作る
    /// </summary>
    /// <param name="screenSize">描画先の画素数（シェーダーの gView.screenSize）</param>
    RenderView MakeView(const Camera& camera, const Vector2& screenSize);

    /// <summary>
    /// カメラを使わず、定数から視点を作る。逆行列は viewProjection と合わせておくこと
    /// </summary>
    RenderView MakeView(const ViewConstants& constants);

    /// <summary>
    /// シェーダーを名前で登録する（同名があればそれを返す）
    /// </summary>
    ShaderAsset& RegisterShader(const std::string& name);

    /// <summary>
    /// name のシェーダーを登録から外す（.shader.json を消したとき用）。マテリアルが指しているので、ShaderAsset は解放しない
    /// </summary>
    void UnregisterShader(const std::string& name);

    /// <summary>
    /// ウィンドウサイズに合わせてスクリーン空間の射影を作り直す
    /// </summary>
    void OnResize(const Vector2& size);

    //=========================================
    //Setter
    //=========================================
    void SetCamera(Camera* camera) { camera_ = camera; }

    /// <summary>
    /// シェーダーへ gOpaqueTexture として渡す SRV（0 なら黒）。半透明の前に写した画面を入れる（本編は RenderPipeline、プレビューと Debug Viewport は PreviewViewport）
    /// </summary>
    void SetOpaqueTexture(uint32_t srvIndex) { opaqueTextureSrv_ = srvIndex; }

    /// <summary>
    /// シェーダーへ gDepthTexture として渡す SRV（0 なら白 = 一番奥）。半透明の前に写した深度を入れる（入れる所は SetOpaqueTexture と同じ）
    /// </summary>
    void SetDepthTexture(uint32_t srvIndex) { depthTextureSrv_ = srvIndex; }

    /// <summary>
    /// 視点の範囲の外にある描画物を描かないか（本編・Debug Viewport・プレビュー・影の視点。false なら全部描く）
    /// </summary>
    void SetFrustumCulling(bool enabled) { frustumCulling_ = enabled; }

    /// <summary>
    /// モデルのファイルから作るマテリアルのシェーダーを、kModelShaderNames のどれかにする（他の名前なら変えない）。読み込み済みのモデルにも効く
    /// </summary>
    void SetDefaultModelShader(std::string_view name);

    //=========================================
    //Getter
    //=========================================
    bool IsFrustumCullingEnabled() const { return frustumCulling_; }
    DX12Basic* GetDX12Basic() const { return dx12_; }
    Camera** GetCamera() { return &camera_; }
    Light* GetLight() const { return light_.get(); }
    SkyLight* GetSkyLight() const { return skyLight_.get(); }
    const RenderView& GetMainView() const { return mainView_; }
    DrawList& GetSceneList() { return sceneList_; }
    const Matrix4x4& GetScreenViewMatrix() const { return screenView_; }
    const Matrix4x4& GetScreenProjectionMatrix() const { return screenProjection_; }

    /// <summary>
    /// 名前で登録したシェーダー（無ければ nullptr）
    /// </summary>
    const ShaderAsset* FindShader(std::string_view name) const;

    /// <summary>
    /// モデルのファイルから作るマテリアルのシェーダー。SetDefaultModelShader は中身を替えるだけで、アドレスは変わらない
    /// </summary>
    const ShaderAsset& GetDefaultModelShader() const { return defaultModelShader_; }

    /// <summary>
    /// 登録したシェーダーの名前（名前順）
    /// </summary>
    std::vector<std::string> GetShaderNames() const;

  private: //非公開関数
    void RegisterBuiltinShaders();

    /// <summary>
    /// filter に合えば描画物の描画キュー（合わなければ値なし）
    /// </summary>
    static std::optional<int32_t> FilterQueue(const DrawItem& item, const DrawFilter& filter);

    /// <summary>
    /// filter に合い、view の範囲に掛かる描画物を、RenderList が描く順に並べて sortEntries_ に入れる（filter の first・count は見ない）
    /// </summary>
    void SortItems(const DrawList& list, const RenderView& view, const DrawFilter& filter);

    /// <summary>
    /// 視点・ライト・シャドウを現在のパイプラインへ渡す
    /// </summary>
    void BindGlobals(const RenderView& view);

    /// <summary>
    /// ジオメトリと描画物ごとの値を渡して描く
    /// </summary>
    /// <param name="material">渡すマテリアル（nullptr なら渡さない。影のパス）</param>
    void DrawItemGeometry(const DrawItem& item, const Material* material);

    /// <summary>
    /// マテリアルの定数に描画物の値を重ねて gMaterial として渡し、マテリアル・描画物のテクスチャを渡す
    /// 描き先がシーン用ならリニアの色と sRGB のビューを、表示用（DX12Basic::kColorFormat）なら値そのままと raw のビューを渡す
    /// </summary>
    void BindMaterial(const DrawItem& item, const Material& material, CommandContext::ShaderBinder& binder);

  private: //メンバー変数
    DX12Basic*                dx12_             = nullptr;
    Camera*                   camera_           = nullptr;  ///< 本編カメラ
    std::unique_ptr<Light>    light_;
    std::unique_ptr<SkyLight> skyLight_;
    RenderView                mainView_{};                  ///< Update で本編カメラから作る
    uint32_t                  opaqueTextureSrv_ = 0;        ///< gOpaqueTexture（0 なら黒）
    uint32_t                  depthTextureSrv_  = 0;        ///< gDepthTexture（0 なら白）
    bool                      frustumCulling_   = true;

    //スクリーン空間（スプライト）
    Matrix4x4 screenView_{};
    Matrix4x4 screenProjection_{};

    //登録
    DrawList               sceneList_;              ///< 本編の描画物（描画キューが kQueueOverlay 以上の物はポストエフェクトの後に描く）
    DrawList*              current_     = nullptr;  ///< Submit の登録先
    std::vector<SortEntry> sortEntries_;            ///< SortItems の結果（RenderList・GetMaskRuns の作業領域）
    std::vector<uint8_t>   constants_;              ///< BindMaterial の作業領域（アップロード用のメモリは読むと遅いので、ここで組んでから写す）

    std::unordered_map<std::string, std::unique_ptr<ShaderAsset>> shaders_;
    std::vector<std::unique_ptr<ShaderAsset>>                     unregisteredShaders_;          ///< 登録から外したシェーダー（マテリアルが指しているので、終了まで持つ）
    ShaderAsset                                                   defaultModelShader_{ "Lit" };  ///< "Lit" か "PBR" の写し
  };

} // namespace Tako
