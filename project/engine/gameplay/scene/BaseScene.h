#pragma once
#include <json_fwd.hpp>

#include <any>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace Tako {

  class Actor;
  class EmitterManager;
  class ForceFieldManager;

  using ActorId = uint64_t;

  /// <summary>
  /// シーン。Actor の入れ物で、シーンファイル（resources/Json/Scenes/名前.scene.json と 名前.scene フォルダー。SceneFile.h）から中身を読む
  /// </summary>
  class TAKO_API BaseScene
  {
  public: //メンバー関数
    BaseScene();

    ~BaseScene();

    //=====================================
    //SceneManager が呼ぶ。順番の決まりはここで守る
    //=====================================
    /// <summary>
    /// シーンファイル（snapshot があればそれ）を読む → playing なら BeginPlay
    /// </summary>
    /// <param name="sceneName">シーンファイルの名前</param>
    /// <param name="snapshot">Stop で戻す内容（nullptr ならファイル）</param>
    /// <param name="playing">Play 中なら true</param>
    void Start(const std::string& sceneName, const nlohmann::json* snapshot, bool playing);

    /// <summary>
    /// Play 中だけ呼ぶ。物理（溜まった時間の分だけ、全 Actor の FixedTick → 1 ステップ → 当たりの通知）→ 全 Actor の Tick → 全 Actor の LateTick → 一時エミッターの寿命。
    /// ポーズ中は TickWhilePaused のコンポーネントだけ動かし、物理は進めない
    /// </summary>
    void UpdateFrame(float deltaTime);

    /// <summary>
    /// 毎フレームの最初に呼ぶ（Edit 中・一時停止中も）。予約された生成・削除をここで行う（前のフレームの GPU 処理が終わった後なので消してよい）
    /// </summary>
    void UpdateAlways();

    /// <summary>
    /// 全 Actor を描画に登録
    /// </summary>
    void DrawFrame();

    /// <summary>
    /// 一番 priority の高い CameraComponent を、Renderer のカメラへ写す。このフレームの Actor の更新が全部済んでから呼ぶ
    /// </summary>
    void ApplyCamera() const;

    /// <summary>
    /// 全 Actor の EndPlay と破棄
    /// </summary>
    void Shutdown();

    /// <summary>
    /// Edit から Play に入るとき、全 Actor の BeginPlay を呼ぶ
    /// </summary>
    void BeginPlay();

    /// <summary>
    /// actors の全コンポーネントの Awake を呼んでから、BeginPlay を呼ぶ（どちらも TCLASS(Order) の順）。Play 中に Actor を作り直したときにも使う
    /// </summary>
    void BeginPlayActors(const std::vector<Actor*>& actors);

    //=====================================
    //Actor
    //=====================================
    /// <summary>
    /// 型名かプレハブ名から Actor を作る。プレハブなら組（根と子孫）を全部作る。シーンに入るのは次のフレームの頭
    /// </summary>
    /// <returns>作った Actor（プレハブなら根）。作れなければ nullptr</returns>
    Actor* Spawn(std::string_view typeOrPrefab);

    /// <summary>
    /// Spawn と同じ物を、決まった ID で作る（通信で、サーバーと同じ ID にする）
    /// </summary>
    /// <param name="ids">プレハブの中の番号 → 付ける ID。表に無い番号の Actor は作らない。Actor の型から作るときは、番号 0 の 1 件</param>
    /// <returns>作った Actor（プレハブなら根）。作れなければ nullptr</returns>
    Actor* SpawnWithIds(std::string_view typeOrPrefab, const std::map<ActorId, ActorId>& ids);

    /// <summary>
    /// SaveActorTree の内容から組を作る（複製・貼り付け）。ID は振り直し、組の中の親と ActorRef は新しい ID を指す。シーンに入るのは次のフレームの頭
    /// </summary>
    /// <param name="keepsOuterRefs">組の外への親と ActorRef を、true なら残す（同じシーンの中の複製）、false なら外す（別のシーンからの貼り付け）</param>
    /// <returns>根。作れなければ nullptr</returns>
    Actor* SpawnTree(const nlohmann::json& tree, bool keepsOuterRefs);

    /// <summary>
    /// 次のフレームの頭で消す。子も一緒に消える
    /// </summary>
    void Destroy(Actor* actor);

    /// <summary>
    /// name を Component::Subscribe で受け取っている全コンポーネント（スクリプトも）の関数を、その場で呼ぶ
    /// </summary>
    /// <param name="payload">受け取る側に渡す値。型は送る側と受け取る側で決める（std::any_cast で取り出す）</param>
    void SendEvent(std::string_view name, const std::any& payload = {});

    /// <summary>
    /// 同じ親の中で、並びを 1 つ前（direction < 0）か後ろへ動かす。Tick と保存はこの並び順
    /// </summary>
    void MoveActor(Actor* actor, int direction);

    /// <summary>
    /// 全 Actor の親と子のポインタを、保存してある親の ID から張り直す（Actor の出入りと親の変更の後に呼ぶ）
    /// </summary>
    void RelinkHierarchy();

    /// <summary>
    /// 全 Actor を JSON にする（シーンファイルの中身）
    /// </summary>
    nlohmann::json Save();

    /// <summary>
    /// 全 Actor を json の内容で作り直す。いつ呼んでもよい（古い Actor は次のフレームの頭まで残し、描画中の物を消さない）
    /// </summary>
    void Load(const nlohmann::json& json);

    /// <summary>
    /// シーンファイルに書く
    /// </summary>
    bool SaveFile();

    //=====================================
    //Getter
    //=====================================
    static std::string GetScenePath(std::string_view sceneName);

    static bool HasSceneFile(std::string_view sceneName);

    /// <summary>
    /// resources/Json/Scenes にあるシーンファイルの名前
    /// </summary>
    static std::vector<std::string> GetSceneFileNames();

    const std::string& GetSceneName() const { return sceneName_; }

    bool IsPlaying() const { return isPlaying_; }

    bool IsPaused() const { return isPaused_; }

    const std::vector<std::unique_ptr<Actor>>& GetActors() const { return actors_; }

    /// <summary>
    /// このシーンのエミッター（パーティクル）。シーンと一緒に消える
    /// </summary>
    EmitterManager& GetEmitterManager() const { return *emitterManager_; }

    /// <summary>
    /// このシーンのフォースフィールド（パーティクルに掛かる力）。シーンと一緒に消える
    /// </summary>
    ForceFieldManager& GetForceFieldManager() const { return *forceFieldManager_; }

    Actor* FindActor(ActorId id) const;

    Actor* FindActor(std::string_view name) const;

    /// <summary>
    /// Inspector の Tags に tag を持つ全 Actor（シーンの並び順）
    /// </summary>
    std::vector<Actor*> FindActorsWithTag(std::string_view tag) const;

    /// <summary>
    /// Actor の追加・削除・値の変更のたびに増える番号（Undo の比較を省くのに使う）
    /// </summary>
    uint64_t GetRevision() const { return revision_; }

    void MarkChanged() { ++revision_; }

    //=====================================
    //Setter
    //=====================================
    /// <summary>
    /// ゲームの進行を止める（UE の SetGamePaused）。描画は続く
    /// </summary>
    void SetPaused(bool paused) { isPaused_ = paused; }

  private: //非公開関数
    /// <summary>
    /// 全部の値が入った JSON 1 件（Actor::Save の形。prefab / node / root があれば、プレハブとのつながりも張る）から Actor を作る
    /// </summary>
    std::unique_ptr<Actor> CreateActor(const nlohmann::json& json);

    /// <summary>
    /// ID を決めて、次のフレームの頭にシーンへ入る列に足す
    /// </summary>
    Actor* AddPending(std::unique_ptr<Actor> actor);

    /// <summary>
    /// シーンの Actor と、このフレームに出した ID のどれとも重ならない、32 ビットの乱数の ID
    /// </summary>
    ActorId NewActorId();

  private: //メンバー変数
    // Actor のコンポーネントがエミッターを消すので、Actor より先に宣言して後に消す
    std::unique_ptr<ForceFieldManager>  forceFieldManager_;
    std::unique_ptr<EmitterManager>     emitterManager_;
    std::string                         sceneName_;
    std::vector<std::unique_ptr<Actor>> actors_;
    std::vector<std::unique_ptr<Actor>> pendingSpawns_;
    std::vector<Actor*>                 pendingDestroys_;
    std::vector<std::unique_ptr<Actor>> retired_;                     ///< Load で外した Actor。次の UpdateAlways で消す
    std::vector<ActorId>                issuedIds_;                   ///< このフレームに出した ID。プレハブの組は、Actor を作る前に ID をまとめて出す
    uint64_t                            revision_           = 0;
    float                               physicsAccumulator_ = 0.0f;   ///< 物理のステップにまだ使っていない時間（秒）
    bool                                isPlaying_          = false;
    bool                                isPaused_           = false;
  };

} // namespace Tako
