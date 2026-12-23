#pragma once
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "MaterialPropertyLayout.h"

namespace Tako {

  class DX12Basic;
  class Material;
  class Shader;
  class ShaderAsset;
  struct PostEffectMaterial;

  /// <summary>
  /// データファイルから作るシェーダーとマテリアルの置き場。C++ を書かずにシェーダーを追加して描画物に使えるようにする。
  ///
  /// EngineResources/shaders/*.shader.json と resources/Shaders/*.shader.json（起動時に全て読み、Debug では保存すると読み直す）
  ///   { "Name": "Hologram", "Fallback": "Lit", "Queue": 3000,
  ///     "Forward": { "VS": "Object3D.VS.hlsl", "PS": "resources/Shaders/Hologram.PS.hlsl", "Blend": "Add", "Cull": "None", "DepthTest": true, "DepthWrite": false, "DepthFunc": "LessEqual" },
  ///     "Properties": { "speed": [0, 10] } }
  ///   Forward があれば描画物のシェーダー（定数は gMaterial、書いていないパスは Fallback から借りる）。Forward と PostEffect は同じファイルに書けない（用途はシェーダーごとに 1 つ）。
  ///   Queue が 3000 以上（半透明）の PS は、宣言していれば gOpaqueTexture（不透明まで描いた画面）と gDepthTexture（不透明までの深度。r に 0〜1、1 が一番奥）を受け取れる。
  ///   Forward をパスの配列にすると上から順に同じ描画物を描く。1 番目のパスがマテリアルの描画設定の上書きと値の並びを受け持ち、他のパスはその値とテクスチャだけを読める。
  ///   "PostEffect": { "PS": "...", "Textures": { "gNoise": "noise.png" } } があればポストエフェクト（定数は gParam）として登録する。
  ///   複数パスは "PostEffect": { "Passes": [ { "PS": "...", "Entry": "BlurX", "Inputs": { "gTexture": "bright" }, "Output": "blurX", "Scale": 0.5 }, ... ] }。
  ///   Inputs は Source（エフェクトの入力）か前のパスの Output 名、書かない gTexture は Source、最後のパスがエフェクトの出力へ書く。gParam は全パスで 1 つの値の組。
  ///   途中のパスの一時 RT は "Scale"（入力に対する大きさ）と "Format": "R16G16B16A16_FLOAT"（kPostEffectFormats の名前。書かなければ入力と同じ）で決まる。
  ///   "Event": "BeforeTransparent" で掛ける位置を選べる（RenderEvent の名前。書かなければ半透明の後のポストエフェクトの段）。
  ///   "Fade": ["intensity"] は一時エフェクト（PostEffectManager::ApplyTemporaryEffect）で時間とともに 0 へ弱める gParam の float の値。
  ///   "Entry" は PS のエントリポイント（既定 main）。ポストエフェクトの PS は gView（時間・画面サイズ・逆行列）と、宣言していれば gDepthTexture も受け取れる。
  ///   "Defaults": { "color": [1, 1, 1, 1] } は値の初期値。Forward も PostEffect も無ければ、登録済みの同名シェーダーに範囲と初期値だけを足す。
  ///   ファイル名だけのシェーダーはエンジンのもの、パス付きは作業ディレクトリ基準
  ///
  /// resources/Materials/{name}.mat.json
  ///   { "Shader": "Hologram", "Queue": 3000, "Blend": "Add", "Cull": "None", "DepthTest": true, "DepthWrite": false, "DepthFunc": "LessEqual",
  ///     "Values": { "color": [0, 1, 1, 0.5] }, "Textures": { "gTexture": "uvChecker.png" } }
  ///   Shader 以外は省略でき、省略した描画設定はシェーダーの値を使い（シェーダーを直すと追従する）、テクスチャは白になる（gNormalTexture は平らな法線。Mesh で描くとき、Mesh::kModelTextureSlots の名前はモデルの画像になる）。
  ///   Shader がポストエフェクトならポストエフェクトのマテリアル（UE の Post Process Material の Material Instance に相当）。
  ///   使うのは Values と Textures だけで、PostEffect Editor や PostEffectManager::AddMaterialEffect でスタックに置く。書かないテクスチャは .shader.json の Textures のまま
  /// </summary>
  class TAKO_API MaterialLibrary {
  private: //定数
    static constexpr std::chrono::milliseconds kShaderCheckInterval{ 500 };  ///< .shader.json の更新を調べる間隔

  private: // シングルトン設定
    static std::unique_ptr<MaterialLibrary> instance_;

    struct Token {};  ///< 外部からの直接生成を防ぐ生成キー
    ~MaterialLibrary() = default;
    MaterialLibrary(MaterialLibrary&) = delete;
    MaterialLibrary& operator=(MaterialLibrary&) = delete;

    friend struct std::default_delete<MaterialLibrary>;

  public:
    explicit MaterialLibrary(Token) {}

  private: //構造体
    struct Asset {
      std::shared_ptr<Material>                     material;  ///< 描画物のシェーダーのとき
      std::shared_ptr<PostEffectMaterial>           post;      ///< ポストエフェクトのシェーダーのとき（material と layout は null）
      std::shared_ptr<const MaterialPropertyLayout> layout;    ///< 値を書いたときのレイアウト（ホットリロードで変わったら名前で移す）
      std::map<std::string, std::string>            textures;  ///< テクスチャ名 → ファイル（保存用）
    };

    struct ShaderInfo {
      std::map<std::string, std::pair<float, float>>  ranges;                     ///< .shader.json の Properties
      nlohmann::json                                  defaults;                   ///< .shader.json の Defaults（値の初期値）
      std::shared_ptr<const MaterialPropertyLayout>   layout;
      uint32_t                                        version           = 0;      ///< layout を作ったときの PS のバージョン
      std::string                                     path;                       ///< 読んだ .shader.json
      std::vector<std::pair<const Shader*, uint32_t>> postEffectShaders;          ///< ポストエフェクトの各パスの PS と、登録したときのバージョン
      bool                                            hasForward        = false;  ///< .shader.json の Forward で描画物のシェーダーを登録した
    };

  public: //メンバー関数
    static MaterialLibrary* GetInstance();

    /// <summary>
    /// エンジンとゲームの .shader.json を読み、シェーダーとポストエフェクトを登録する。Renderer と PostEffectManager の初期化後に呼ぶ
    /// </summary>
    void Initialize(DX12Basic* dx12);

    void Finalize();

    /// <summary>
    /// 更新された .shader.json を読み直し、シェーダーのホットリロードで定数の並びが変わったマテリアルへ値を名前で移す（Debug）
    /// </summary>
    void Update();

    /// <summary>
    /// .shader.json を読み、シェーダーとポストエフェクトを登録し直す
    /// </summary>
    /// <returns>読めない・コンパイルできなければ false（今の登録を残す）</returns>
    bool LoadShaderFile(const std::string& path);

    /// <summary>
    /// .shader.json の内容で登録し直す（エディタの保存前の内容に使う）
    /// </summary>
    /// <param name="path">内容の元のファイル（PS の再コンパイル時に読み直す先）</param>
    /// <returns>読めない・コンパイルできなければ false（今の登録を残す）</returns>
    bool ApplyShaderText(const std::string& path, const std::string& text);

    /// <summary>
    /// path の最後の読み込みが失敗していれば、その理由（成功していれば nullptr）
    /// </summary>
    const std::string* FindLoadError(const std::string& path) const;

    /// <summary>
    /// resources/Materials/{name}.mat.json を読む。読み込み済みなら同じマテリアルを返す（複数の描画物で共有する）
    /// </summary>
    /// <returns>読めない、またはポストエフェクトのマテリアルなら nullptr</returns>
    std::shared_ptr<Material> Load(const std::string& name);

    /// <summary>
    /// ポストエフェクトのマテリアルを読む。読み込み済みなら同じものを返す（中身は Material Editor の編集でその場で変わる）
    /// </summary>
    /// <returns>読めない、または描画物のマテリアルなら nullptr</returns>
    std::shared_ptr<const PostEffectMaterial> LoadPostEffect(const std::string& name);

    /// <summary>
    /// shaderName の既定値で新しいマテリアルを作る（保存するまでファイルは無い）。用途はシェーダーで決まる
    /// </summary>
    /// <returns>シェーダーが無ければ false</returns>
    bool Create(const std::string& name, const std::string& shaderName);

    bool Save(const std::string& name) const;

    /// <summary>
    /// Save が書く内容（JSON 文字列）
    /// </summary>
    std::string Serialize(const std::string& name) const;

    /// <summary>
    /// .mat.json の内容をマテリアルに当てはめる（シェーダーが変われば値は名前で引き継ぐ）
    /// </summary>
    bool Apply(const std::string& name, const std::string& text);

    /// <summary>
    /// マテリアルの値の編集 UI を描く（Debug のみ）
    /// </summary>
    /// <returns>値を変えたら true</returns>
    bool DrawValues(const std::string& name);

    /// <summary>
    /// シェーダーの Forward パスの PS から作る値の並び
    /// </summary>
    std::shared_ptr<const MaterialPropertyLayout> GetLayout(const ShaderAsset& shader);

    /// <summary>
    /// テクスチャを読み、SRV インデックスにする（空・見つからなければ white.png。gNormalTexture なら平らな法線の画像）。
    /// gNormalTexture と gOrmTexture の画像は色ではないので、リニアに直さずに読む設定にする（TextureManager::SetColorTexture）
    /// </summary>
    /// <param name="file">TextureManager のキー（テクスチャフォルダからの相対パスか、EngineResources/・resources/ から始まるパス）</param>
    /// <param name="slot">渡す先の、シェーダーの中の名前</param>
    static uint32_t ResolveTexture(const std::string& file, std::string_view slot = {});

#ifdef TAKO_EDITOR
    /// <summary>
    /// name のマテリアルを、読み込み済みの一覧から外す（ファイルを消したとき用）。使っている側は、持っている間そのまま使える
    /// </summary>
    void Unload(const std::string& name);

    /// <summary>
    /// path の .shader.json が登録したシェーダーとポストエフェクトを外す（ファイルを消したとき用）
    /// </summary>
    void UnloadShaderFile(const std::string& path);

    /// <summary>
    /// シェーダー shader を使うマテリアルの名前（読み込んでいない .mat.json も含む）
    /// </summary>
    std::vector<std::string> FindMaterialsUsingShader(const std::string& shader) const;
#endif

    //=========================================
    //Getter
    //=========================================
    /// <summary>
    /// resources/Materials にあるマテリアルの名前
    /// </summary>
    std::vector<std::string> GetMaterialFileNames() const;

    /// <summary>
    /// 読む対象の .shader.json（エンジン → ゲームの順、フォルダ内は名前順）
    /// </summary>
    std::vector<std::string> GetShaderFiles() const;

    /// <summary>
    /// 読み込み済み（または作成済み）の描画物のマテリアル（無い、またはポストエフェクトのマテリアルなら nullptr）
    /// </summary>
    std::shared_ptr<Material> Find(const std::string& name) const;

    /// <summary>
    /// 読み込み済み（または作成済み）のポストエフェクトのマテリアルか
    /// </summary>
    bool IsPostEffectMaterial(const std::string& name) const;

    /// <summary>
    /// 読み込み済み（または作成済み）のポストエフェクトのマテリアルの名前
    /// </summary>
    std::vector<std::string> GetPostEffectMaterialNames() const;

    /// <summary>
    /// ポストエフェクトのマテリアルに使えるシェーダー（.shader.json の PostEffect）の名前
    /// </summary>
    std::vector<std::string> GetPostEffectShaderNames() const;

  private: //非公開関数
    /// <summary>
    /// resources/Materials/{name}.mat.json を、書かれたシェーダーの用途で読む（読み込み済みなら何もしない）
    /// </summary>
    /// <returns>読めなければ false</returns>
    bool LoadAsset(const std::string& name);

    /// <summary>
    /// path の .shader.json から登録したポストエフェクトを外す（ファイルを消した・名前を変えた・PostEffect を消したとき）
    /// </summary>
    /// <param name="keep">外さない名前（読み直したファイルが今も登録する名前）</param>
    void UnregisterPostEffects(const std::string& path, std::string_view keep = {});

    /// <summary>
    /// 定数を 0 → シェーダーの Defaults → previous の順で入れ直す（asset.layout の大きさで確保し直す）
    /// </summary>
    void ResetValues(Asset& asset, const nlohmann::json& previous);

    /// <summary>
    /// レイアウトに無いテクスチャを外し、レイアウトにあって未設定のものを仮の画像にする（ポストエフェクトのマテリアルは未設定のものを .shader.json の Textures のままにする）
    /// </summary>
    void FitTextures(Asset& asset) const;

  private: //メンバー変数
    DX12Basic*                        dx12_    = nullptr;
    std::map<std::string, Asset>      assets_;             ///< マテリアル名ごと
    std::map<std::string, ShaderInfo> shaders_;            ///< シェーダー名ごと

    //.shader.json の更新の検出
    std::map<std::string, std::filesystem::file_time_type> shaderFileTimes_;  ///< 最後に読んだときの更新時刻
    std::chrono::steady_clock::time_point                  lastShaderCheck_{};
    std::map<std::string, std::string>                     loadErrors_;       ///< .shader.json のパスごとの最後の失敗の理由
  };

} // namespace Tako
