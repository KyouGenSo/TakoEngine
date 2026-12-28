#pragma once
#include "ActorRef.h"
#include "BinaryPropertyVisitor.h"
#include "ByteStream.h"
#include "Component.h"
#include "NetworkManager.h"

#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Tako {

  class BaseScene;

  /// <summary>
  /// RPC を実行する所
  /// </summary>
  enum class RpcTarget : uint8_t {
    Server,          ///< サーバー。どの PC からも送れる
    Owner,           ///< この Actor の持ち主。サーバーだけが送れる
    ClientsAndHost,  ///< 全部のプレイヤー（ホストも）。サーバーだけが送れる
  };

  /// <summary>
  /// RpcTarget::Server の RPC を、誰から受け取るか
  /// </summary>
  enum class RpcPermission : uint8_t {
    Owner,     ///< この Actor の持ち主だけ。他の人からの物は捨てる
    Everyone,
  };

  /// <summary>
  /// 通信で同期する Actor の印（Unity の NetworkObject）。プレハブの根か、シーンに置いた Actor に付ける。
  /// サーバーで BaseScene::Spawn すると全部の PC に現れ、サーバーで消すと全部の PC で消える。
  /// この Actor と子の TPROPERTY(Replicated) は、サーバーで変えると全部の PC に届く。
  /// 親子の付け替え・後から足したコンポーネント・Active は同期しない
  /// </summary>
  TCLASS(DisplayName = "Network Object", Category = "Network", Order = -1000)
  class TAKO_API NetworkObjectComponent final : public Component {
    GENERATED_BODY()

  public: //メンバー関数
    NetworkObjectComponent() = default;

    ~NetworkObjectComponent() override;

    void BeginPlay() override;

    /// <summary>
    /// BeginPlay より前に届いていた RPC と OnReplicated を、ここで配る
    /// </summary>
    void Tick(float deltaTime) override;

    void EndPlay() override;

    /// <summary>
    /// 引数のある RPC を受け取る関数を登録する。全部の PC で、BeginPlay で登録する
    /// </summary>
    /// <param name="listener">登録するスクリプト（this）。これが消えた後は、呼ばない</param>
    /// <param name="handler">引数（TSTRUCT）と、送ったプレイヤーを受け取る。引数は相手が書いた値なので、サーバーでは範囲を確かめてから使う</param>
    /// <param name="permission">RpcTarget::Server で送られてきたときに、誰からの物を受け取るか</param>
    template<class T>
    void RegisterRpc(const Component* listener, std::string_view name, std::function<void(const T& arguments, ClientId sender)> handler, RpcPermission permission = RpcPermission::Owner)
    {
      AddRpc(listener, name, permission, [handler = std::move(handler)](ByteReader& in, ClientId sender) {
        T                 arguments{};
        BinaryReadVisitor visitor(in);
        arguments.Reflect(visitor);
        if (!in.IsValid()) { return false; }
        handler(arguments, sender);
        return true;
      });
    }

    /// <summary>
    /// 引数の無い RPC を受け取る関数を登録する
    /// </summary>
    void RegisterRpc(const Component* listener, std::string_view name, std::function<void(ClientId sender)> handler, RpcPermission permission = RpcPermission::Owner)
    {
      AddRpc(listener, name, permission, [handler = std::move(handler)](ByteReader&, ClientId sender) {
        handler(sender);
        return true;
      });
    }

    /// <summary>
    /// target の PC で、name で登録した関数を呼ぶ。必ず、送った順に届く。target がこの PC なら（オフラインならいつも）、その場で呼ぶ
    /// </summary>
    template<class T>
    void SendRpc(RpcTarget target, std::string_view name, const T& arguments)
    {
      T                  copy = arguments;
      ByteWriter         bytes;
      BinaryWriteVisitor visitor(bytes);
      copy.Reflect(visitor);
      SendRpcBytes(target, name, bytes.GetBytes());
    }

    void SendRpc(RpcTarget target, std::string_view name) { SendRpcBytes(target, name, {}); }

    //=====================================
    //NetworkManager が呼ぶ
    //=====================================
    /// <summary>
    /// サーバー：同期する Actor と、Replicated のあるコンポーネントを数え上げる
    /// </summary>
    void PrepareSync();

    /// <summary>
    /// サーバー：他の PC で同じ物を作るのに要る全部（元のプレハブ・ID・持ち主・今の値と位置）を書く
    /// </summary>
    void WriteSpawn(ByteWriter& out);

    /// <summary>
    /// クライアント：WriteSpawn の内容から、scene の Actor に値を入れる（無ければ作る）
    /// </summary>
    /// <returns>作れなければ nullptr</returns>
    static NetworkObjectComponent* ReadSpawn(ByteReader& in, BaseScene& scene);

    /// <summary>
    /// サーバー：前に呼んだときから変わった Replicated の値を書く
    /// </summary>
    /// <returns>変わった物が無ければ、何も書かずに false</returns>
    bool WriteChanges(ByteWriter& out);

    void ReadChanges(ByteReader& in) { ReadValues(in); }

    /// <summary>
    /// 届いた RPC を実行する。まだ BeginPlay の前なら、終わるまで取っておく
    /// </summary>
    /// <param name="isToServer">RpcTarget::Server の RPC なら true。このときだけ、RpcPermission を確かめる</param>
    void ReceiveRpc(std::span<const uint8_t> message, ClientId sender, bool isToServer);

    /// <summary>
    /// この Actor と子の Actor 全部に行う
    /// </summary>
    /// <param name="function">引数は、他の PC と同じ Actor を指す番号と、Actor</param>
    void ForEachActor(const std::function<void(uint32_t index, Actor& actor)>& function) const;

    //=====================================
    //Setter
    //=====================================
    /// <summary>
    /// 持ち主のプレイヤーを決める（サーバーだけ）。既定はサーバー
    /// </summary>
    void SetOwnerClientId(ClientId owner);

    /// <summary>
    /// クライアント：サーバーが決めた持ち主を入れる
    /// </summary>
    void ApplyOwner(ClientId owner);

    void SetSpawned(bool isSpawned) { isSpawned_ = isSpawned; }

    //=====================================
    //Getter
    //=====================================
    ClientId GetOwnerClientId() const { return owner_; }

    /// <summary>
    /// この PC のプレイヤーが持ち主なら true（オフラインでは、持ち主を決めていない物も true）。入力で動かすのは、これが true のときだけにする
    /// </summary>
    bool IsOwner() const;

    /// <summary>
    /// サーバーでは全員へ知らせた後、クライアントではサーバーから届いた後に true
    /// </summary>
    bool IsSpawned() const { return isSpawned_; }

    bool IsDestroyedWithOwner() const { return destroyWithOwner_; }

    /// <summary>
    /// 前に呼んだときから、サーバーで持ち主が変わっていれば true
    /// </summary>
    bool TakeOwnerChange() { return std::exchange(hasOwnerChanged_, false); }

    /// <summary>
    /// ForEachActor の番号の Actor。もう無ければ nullptr
    /// </summary>
    Actor* FindActor(uint32_t index) const;

    /// <summary>
    /// actor か、その親をたどって最初に見つかる Network Object。無ければ nullptr
    /// </summary>
    static NetworkObjectComponent* FindFor(const Actor& actor);

  private: //構造体
    /// <summary>
    /// Replicated のある、コンポーネント（か、中のスクリプト）1 つ
    /// </summary>
    struct ReplicatedValues {
      uint32_t             actorIndex;
      uint32_t             componentIndex;
      std::vector<uint8_t> bytes;  ///< 最後に送った値
      std::vector<size_t>  ends;   ///< bytes の中の、プロパティごとの終わり
    };

    struct Rpc {
      uint32_t                                             id;        ///< 名前のハッシュ
      std::string                                          name;
      const Component*                                     listener;
      RpcPermission                                        permission;
      std::function<bool(ByteReader& in, ClientId sender)> invoke;    ///< 引数を読めなければ false
    };

    struct PendingRpc {
      std::vector<uint8_t> message;
      ClientId             sender;
      bool                 isToServer;
    };

  private: //非公開関数
    void AddRpc(const Component* listener, std::string_view name, RpcPermission permission, std::function<bool(ByteReader& in, ClientId sender)> invoke);

    void SendRpcBytes(RpcTarget target, std::string_view name, std::span<const uint8_t> arguments);

    /// <summary>
    /// Replicated の値を、コンポーネントごとに書く
    /// </summary>
    /// <param name="isFull">true なら全部、false なら最後に送った値から変わったプロパティだけ</param>
    /// <returns>書いたコンポーネントの数</returns>
    uint32_t WriteValues(ByteWriter& out, bool isFull);

    void ReadValues(ByteReader& in);

    /// <summary>
    /// Replicated と RPC を持つ相手。Script コンポーネントなら、中のスクリプト。無ければ nullptr
    /// </summary>
    Component* FindTarget(uint32_t actorIndex, uint32_t componentIndex) const;

    bool HasComponent(const Component* component) const;

  private: //メンバー変数
    TPROPERTY(Edit, Tooltip = "持ち主のプレイヤーが抜けたとき、この Actor も消す。オフなら、持ち主がサーバーに戻る")
    bool destroyWithOwner_ = true;

    ClientId                                   owner_           = kServerClientId;
    bool                                       hasOwnerChanged_ = false;
    bool                                       isSpawned_       = false;
    bool                                       hasTicked_       = false;            ///< 全部のスクリプトの BeginPlay が済んでいる
    std::vector<ActorId>                       actorIds_;                           ///< 同期する Actor。先頭が自分。並びは、どの PC でも同じ
    std::vector<ReplicatedValues>              values_;                             ///< サーバーだけが使う
    std::vector<Rpc>                           rpcs_;
    std::vector<PendingRpc>                    pendingRpcs_;                        ///< BeginPlay より前に届いた分
    std::vector<std::pair<uint32_t, uint32_t>> pendingNotifies_;                    ///< OnReplicated をまだ呼んでいない、Actor とコンポーネントの番号
  };

} // namespace Tako
