#pragma once
#include "DrawList.h"
#include <d3d12.h>
#include <unordered_map>
#include <map>
#include <span>
#include<wrl.h>
#include "ModelStruct.h"

#include <assimp/scene.h>

#include "AABB.h"
#include "Mesh.h"

namespace Tako {

  class ModelBasic;
  class DX12Basic;

  /// <summary>
  /// 3D モデル管理クラス
  /// アニメーション、スキニング、マテリアル対応
  /// </summary>
  class TAKO_API Model
  {
  public: //メンバー関数
    Model() = default;
    Model(const Model&) = delete;
    Model& operator=(const Model&) = delete;

    /// <summary>
    /// デストラクタ
    /// </summary>
    ~Model();

    /// <summary>
    /// 初期化
    /// </summary>
    /// <param name="modelBasic">モデル基本システムへのポインタ</param>
    /// <param name="fileName">読み込むモデルファイル名</param>
    void Initialize(ModelBasic* modelBasic, const std::string& fileName);

    /// <summary>
    /// コード生成 Mesh から Primitive Model を初期化（ファイル読み込みをスキップ）
    /// </summary>
    /// <param name="modelBasic">モデル基本システムへのポインタ</param>
    /// <param name="mesh">事前に生成済みの Mesh</param>
    /// <param name="debugName">ImGui 識別用の仮想名（例: "&lt;Primitive_Cube&gt;"）</param>
    void InitializeFromPrimitive(ModelBasic* modelBasic, std::unique_ptr<Mesh> mesh, const std::string& debugName);

    /// <summary>
    /// 終了処理
    /// </summary>
    void Finalize();

    /// <summary>
    /// 更新
    /// </summary>
    void Update();

    /// <summary>
    /// 各メッシュを描画リストへ登録する（スキニングはこの時点で計算する）
    /// </summary>
    /// <param name="item">描画物ごとの値（変換行列・並び順など）</param>
    /// <param name="world">マルチメッシュのノード階層を解くワールド行列</param>
    /// <param name="slots">メッシュ番号ごとの値（空ならメッシュ自身のマテリアルと表示で描く）</param>
    void Draw(const DrawItem& item, const Matrix4x4& world, std::span<const MeshDrawSlot> slots = {});

    /// <summary>
    /// 各メッシュをインスタンシング描画として登録する（スキニングは未対応）
    /// </summary>
    /// <param name="item">インスタンス数と gInstanceData を設定した描画物</param>
    void DrawInstanced(const DrawItem& item);

    /// <summary>
    /// レイが表示中のメッシュに当たる一番手前の位置（origin + direction * t の t）。Draw と同じ行列で調べ、当たらなければ値なし
    /// </summary>
    /// <param name="world">Draw に渡すのと同じワールド行列</param>
    /// <param name="slots">Draw に渡すのと同じ、メッシュ番号ごとの値</param>
    std::optional<float> Raycast(const Vector3& origin, const Vector3& direction, const Matrix4x4& world, std::span<const MeshDrawSlot> slots = {}) const;

    /// <summary>
    /// 表示中のメッシュの全部の三角形を、world で移した頂点と添字（3 つで 1 枚）として足す。スキニング付きのモデルは、バインドポーズの形
    /// </summary>
    void AppendTriangles(const Matrix4x4& world, std::vector<Vector3>& positions, std::vector<uint32_t>& indices) const;

    /// <summary>
    /// 表示中のメッシュを全部囲む、ワールドの箱。Draw と同じ行列で求め、表示中のメッシュが無ければ値なし
    /// </summary>
    /// <param name="world">Draw に渡すのと同じワールド行列</param>
    /// <param name="slots">Draw に渡すのと同じ、メッシュ番号ごとの値</param>
    std::optional<AABB> GetWorldBounds(const Matrix4x4& world, std::span<const MeshDrawSlot> slots = {}) const;

    /// <summary>
    /// obj ファイルの読み込む
    ///	</summary>
    /// <param name="directoryPath">モデルファイルのディレクトリパス</param>
    /// <param name="fileName">モデルファイル名</param>
    void LoadModelFile(const std::string& directoryPath, const std::string& fileName);

    /// <summary>
    /// デバッグ UI を表示
    /// </summary>
    void DrawImGui();

    /// <summary>
    /// クローン
    ///	</summary>
    std::unique_ptr<Model> Clone() const;

    /// <summary>
    /// アニメーションを一時停止
    /// </summary>
    void PauseAnimation() { isPaused_ = true; }

    /// <summary>
    /// アニメーションを再生再開
    /// </summary>
    void ResumeAnimation() { isPaused_ = false; }

    //============================================================
    //Setter
    //============================================================
    void SetShininess(float shininess);
    void SetEnableLighting(bool enableLighting);
    void SetEnableHighlight(bool enableHighlight);
    void SetMaterialColor(const Color& color);
    void SetUvTransform(const Transform& uvTransform);
    void SetEnvironmentTexture(uint32_t textureIndex);
    void SetEnableEnvMap(bool enableEnvMap);
    void SetEnvMapCoefficient(float coefficient);
    void SetTexture(const std::string& fileName);

    /// <summary>
    /// メッシュの描画に使うマテリアルを差し替える（nullptr で既定に戻す）
    /// </summary>
    void SetMaterial(size_t meshIndex, std::shared_ptr<Material> material);
    static void SetShowSkeletonDebug(bool show) { s_showSkeletonDebug = show; }
    void SetAnimationSpeed(float speed) { animationSpeed_ = speed; }

    /// <summary>
    /// メッシュ名を指定して表示・非表示を設定
    /// </summary>
    /// <param name="name">メッシュ名</param>
    /// <param name="visible">表示する場合 true</param>
    void SetMeshVisible(const std::string& name, bool visible);

    /// <summary>
    /// アニメーションを切り替える
    /// </summary>
    /// <param name="animationName">アニメーション名</param>
    void SetAnimation(const std::string& animationName);

    /// <summary>
    /// アニメーションを補間付きで切り替える
    /// </summary>
    /// <param name="animationName">アニメーション名</param>
    /// <param name="transitionDuration">遷移時間（秒）</param>
    void SetAnimation(const std::string& animationName, float transitionDuration);

    /// <summary>
    /// アニメーションのループ設定を変更
    /// </summary>
    /// <param name="animationName">アニメーション名</param>
    /// <param name="loop">ループするかどうか</param>
    void SetAnimationLoop(const std::string& animationName, bool loop);

    /// <summary>
    /// 別のファイルのアニメーションを、このモデルの物として持つ（前に渡した分は外す）。名前はファイル名で、複数入ったファイルだけ中の名前
    /// </summary>
    /// <param name="files">モデルのフォルダーからのパス（拡張子付き）。空の要素は飛ばす</param>
    void SetAnimationFiles(const std::vector<std::string>& files);

    /// <summary>
    /// 今のアニメーションの再生位置（秒）を決める。0 から長さまでに収める
    /// </summary>
    void SetAnimationTime(float time);

    //============================================================
    //Getter
    //============================================================
    const Matrix4x4& GetLocalMatrix() const { return rootNode_.localMatrix; }
    const Skeleton& GetSkeleton() const { return skeleton_; }
    bool HasAnimation() const { return hasAnimation_; }
    bool HasSkeleton() const { return hasSkeleton_; }
    static bool GetShowSkeletonDebug() { return s_showSkeletonDebug; }
    const std::string& GetCurrentAnimationName() const { return currentAnimationName_; }
    float GetAnimationSpeed() const { return animationSpeed_; }
    bool IsAnimationPaused() const { return isPaused_; }

    /// <summary>
    /// 指定インデックスの Mesh を取得 (非所有)。範囲外なら nullptr。
    /// MeshEmitter 等で頂点・インデックス情報を参照したい用途向け。
    /// </summary>
    Mesh* GetMesh(size_t index = 0) const {
      return index < meshes_.size() ? meshes_[index].get() : nullptr;
    }

    /// <summary>
    /// 保持メッシュ数。複数メッシュの gltf を扱う場合に使う。
    /// </summary>
    size_t GetMeshCount() const { return meshes_.size(); }

    /// <summary>
    /// メッシュ名から Mesh を取得。見つからなければ nullptr。
    /// </summary>
    /// <param name="name">メッシュ名</param>
    /// <returns>該当する Mesh（無ければ nullptr）</returns>
    Mesh* GetMeshByName(const std::string& name) const;

    /// <summary>
    /// 全メッシュ名のリストを取得
    /// </summary>
    /// <returns>メッシュ名のリスト</returns>
    std::vector<std::string> GetMeshNames() const;

    /// <summary>
    /// メッシュ名を指定して表示状態を取得
    /// </summary>
    /// <param name="name">メッシュ名</param>
    /// <returns>表示中なら true</returns>
    bool IsMeshVisible(const std::string& name) const;

    /// <summary>
    /// 指定した Joint のワールド座標変換行列を取得
    /// </summary>
    /// <param name="jointName">Joint 名</param>
    /// <param name="worldMatrix">モデルのワールド行列</param>
    /// <returns>Joint のワールド座標変換行列</returns>
    Matrix4x4 GetJointWorldMatrix(const std::string& jointName, const Matrix4x4& worldMatrix) const;

    /// <summary>
    /// マテリアルカラーを取得
    /// </summary>
    /// <returns>マテリアルカラー（RGBA）</returns>
    Color GetMaterialColor() const;

    /// <summary>
    /// 登録されているアニメーション名のリストを取得
    /// </summary>
    /// <returns>アニメーション名のリスト</returns>
    std::vector<std::string> GetAnimationNames() const;

    /// <summary>
    /// アニメーションがループ設定されているかを取得
    /// </summary>
    /// <param name="animationName">アニメーション名</param>
    /// <returns>ループ設定されていれば true</returns>
    bool IsAnimationLooping(const std::string& animationName) const;

    /// <summary>
    /// アニメーションが終了したかを取得（ループしない場合のみ有効）
    /// </summary>
    /// <param name="animationName">アニメーション名</param>
    /// <returns>アニメーションが終了していれば true</returns>
    bool IsAnimationFinished(const std::string& animationName) const;

    /// <summary>
    /// 今のアニメーションの再生位置（秒）。アニメーションが無ければ 0
    /// </summary>
    float GetAnimationTime() const;

    /// <summary>
    /// 今のアニメーションの長さ（秒）。アニメーションが無ければ 0
    /// </summary>
    float GetAnimationDuration() const;

  private: //非公開関数
    /// <summary>
    /// ノード階層で座標変換行列を処理して描画
    /// </summary>
    /// <param name="node">処理対象のノード</param>
    /// <param name="parentGlobalMatrix">親ノードのグローバル変換行列</param>
    /// <param name="world">ワールド変換行列</param>
    void ProcessNodeHierarchy(const Node& node, const Matrix4x4& parentGlobalMatrix, const Matrix4x4& world, const DrawItem& item, std::span<const MeshDrawSlot> slots);

    /// <summary>
    /// メッシュ番号のスロットの値を item に入れて登録する（非表示なら登録しない）
    /// </summary>
    void SubmitMesh(size_t meshIndex, DrawItem item, std::span<const MeshDrawSlot> slots) const;

    /// <summary>
    /// 表示中のメッシュごとに、Draw で使うのと同じワールド行列を fn(メッシュ, 行列) へ渡す
    /// </summary>
    template<class Fn>
    void ForEachVisibleMesh(const Matrix4x4& world, std::span<const MeshDrawSlot> slots, Fn&& fn) const;

    /// <summary>
    /// Skeleton のデバグ用描画
    /// </summary>
    /// <param name="world">ワールド変換行列</param>
    void DrawSkeleton(Matrix4x4 world);

    /// <summary>
    /// アニメーションの読み込み
    /// </summary>
    /// <param name="directoryPath">アニメーションファイルのディレクトリパス</param>
    /// <param name="fileName">アニメーションファイル名</param>
    void LoadAnimationFile(const std::string& directoryPath, const std::string& fileName);

    /// <summary>
    /// スキニング処理関連
    /// </summary>
    void InitializeMatrixPalette();
    void PrepareSkinning();
    void ExecuteSkinning();

    /// <summary>
    /// ノード読み込み
    /// </summary>
    /// <param name="node">Assimp ノードポインタ</param>
    /// <returns>読み込まれたノード</returns>
    Node ReadNode(aiNode* node);

    /// <summary>
    /// Joint の生成
    /// </summary>
    /// <param name="node">ノード情報</param>
    /// <param name="parentIndex">親ジョイントのインデックス（ルートの場合は nullopt）</param>
    /// <param name="joints">ジョイント配列（出力先）</param>
    /// <returns>生成されたジョイントのインデックス</returns>
    int32_t CreateJoint(const Node& node, const std::optional<int32_t>& parentIndex, std::vector<Joint>& joints);

    /// <summary>
    /// Skeleton の生成
    /// </summary>
    /// <param name="rootNode">ルートノード</param>
    /// <returns>生成されたスケルトン</returns>
    Skeleton CreateSkeleton(const Node& rootNode);

    /// <summary>
    /// キーフレームの値を計算（Vector3版）
    /// </summary>
    /// <param name="keyFrames">キーフレーム配列</param>
    /// <param name="time">現在の時間</param>
    /// <returns>補間された Vector3値</returns>
    Vector3 CalcKeyFrameValue(const std::vector<KeyFrameVector3>& keyFrames, float time);

    /// <summary>
    /// キーフレームの値を計算（Quaternion 版）
    /// </summary>
    /// <param name="keyFrames">キーフレーム配列</param>
    /// <param name="time">現在の時間</param>
    /// <returns>補間された Quaternion 値</returns>
    Quaternion CalcKeyFrameValue(const std::vector<KeyFrameQuaternion>& keyFrames, float time);

    /// <summary>
    /// アニメーションの更新
    /// </summary>
    /// <param name="deltaTime">前フレームからの経過時間（秒）</param>
    void UpdateAnimation(float deltaTime);

    /// <summary>
    /// ノード階層のアニメーション更新
    /// </summary>
    /// <param name="node">更新対象のノード</param>
    /// <param name="time">アニメーション時間</param>
    void UpdateNodeHierarchyAnimation(Node& node, float time);

    /// <summary>
    /// skeleton の更新
    /// </summary>
    void UpdateSkeleton();

    /// <summary>
    /// アニメーションを適用
    /// </summary>
    /// <param name="time">アニメーション時間</param>
    void UpdateSkeletonAnimation(float time);

    /// <summary>
    /// スキニング関連リソースの解放
    /// </summary>
    void ReleaseSkinningSRVIndex();

    /// <summary>
    /// ボーンごとに、影響する頂点を囲む箱（jointBounds_）を求める
    /// </summary>
    void InitializeJointBounds();

    /// <summary>
    /// 今のポーズでスキニングした頂点を全部囲む箱（スケルトン空間）
    /// パレットにポーズを書く前（頂点がバインドポーズのまま）と、ボーンに付いた頂点が無いときは値なし
    /// </summary>
    std::optional<AABB> GetPoseBounds() const;

    /// <summary>
    /// ジョイント階層を再帰的に表示（ImGui 用）
    /// </summary>
    /// <param name="jointIndex">表示するジョイントのインデックス</param>
    /// <param name="depth">階層の深さ（インデント用）</param>
    void DrawJointHierarchy(int32_t jointIndex, int depth = 0);

    /// <summary>
    /// ノード階層を再帰的に表示（ImGui 用）
    /// </summary>
    /// <param name="node">表示するノード</param>
    /// <param name="depth">階層の深さ（インデント用）</param>
    void DrawNodeHierarchyImGui(const Node& node, int depth = 0);

    /// <summary>
    /// 現在のポーズを保存
    /// </summary>
    void SaveCurrentPose();

    /// <summary>
    /// ノードのポーズを再帰的に保存
    /// </summary>
    /// <param name="node">保存対象のノード</param>
    void SaveNodePose(const Node& node);

  private: //メンバー変数
    ModelBasic* modelBasic_;  ///< モデル基本システムへのポインタ
    DX12Basic*  dx12_;        ///< DirectX12基盤システムへのポインタ

    std::string directoryFolderName_;  ///< モデルファイルのディレクトリパス
    std::string ModelFolderName_;      ///< モデルフォルダ名
    std::string modelFileName_;        ///< モデルファイル名

    //モデルデータ
    std::vector<std::unique_ptr<Mesh>> meshes_;  ///< メッシュデータ配列

    //ノードデータ
    Node rootNode_;  ///< ルートノード（階層構造の起点）

    //テクスチャキャッシュ
    std::unordered_map<std::string, TextureData> textureCache_;  ///< テクスチャデータのキャッシュ

    //スケルトン・アニメーション関連
    std::map<std::string, Animation> animations_;                    ///< 複数アニメーション対応のアニメーションマップ
    std::string                      currentAnimationName_;          ///< 現在再生中のアニメーション名
    std::map<std::string, float>     animationTimes_;                ///< 各アニメーションの再生時間
    std::vector<std::string>         externalAnimationNames_;        ///< SetAnimationFiles で足したアニメーションの名前
    Skeleton                         skeleton_;                      ///< スケルトン情報
    bool                             hasAnimation_         = false;  ///< アニメーション有無フラグ
    bool                             hasSkeleton_          = false;  ///< スケルトン有無フラグ

    //スキニング関連
    std::vector<Matrix4x4>                 inverseBindMatrices_;          ///< 逆バインド行列配列
    Microsoft::WRL::ComPtr<ID3D12Resource> paletteResource_;              ///< スキニング用パレットリソース
    std::span<WellForGPU>                  mappedPalette_;                ///< マップされたパレットメモリ
    uint32_t                               paletteSrvIndex_     = 0;      ///< パレット SRV インデックス
    std::map<std::string, JointWeightData> skinClusterData_;              ///< スキンクラスターデータマップ
    std::vector<MeshSkinClusterData>       meshSkinClusterData_;          ///< メッシュごとのスキンクラスターデータ
    std::vector<std::optional<AABB>>       jointBounds_;                  ///< ボーンごとの、影響する頂点を囲む箱（ボーンのローカル。影響する頂点が無ければ値なし）
    bool                                   isPoseApplied_       = false;  ///< パレットにポーズを書いたか（書くまで、頂点はバインドポーズのまま）

    //デバッグ表示用
    static bool s_showSkeletonDebug;       ///< 全体的なスケルトン表示 ON/OFF
    int         expandState_        = 0;   ///< ImGUI 展開状態（0:通常, 1:全展開, 2:全折畳）
    int32_t     hoveredJointIndex_  = -1;  ///< ホバー中のジョイントインデックス（-1:なし）

    //アニメーション遷移関連
    AnimationTransitionState previousPose_;                ///< 遷移前のポーズ
    float                    transitionDuration_ = 0.0f;   ///< 遷移時間（秒）
    float                    transitionTime_     = 0.0f;   ///< 現在の遷移経過時間
    bool                     isTransitioning_    = false;  ///< 遷移中フラグ

    //アニメーション再生制御
    float animationSpeed_ = 1.0f;   ///< アニメーション再生速度（1.0f が通常速度）
    bool  isPaused_       = false;  ///< アニメーション一時停止フラグ

    //アニメーションループ制御
    std::map<std::string, bool> animationLoopSettings_;  ///< 各アニメーションのループ設定
    std::map<std::string, bool> animationFinished_;      ///< 各アニメーションの終了フラグ
  };

} // namespace Tako