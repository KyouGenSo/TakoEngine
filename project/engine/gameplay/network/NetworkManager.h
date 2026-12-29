#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace Tako {

  class NetworkObjectComponent;
  class NetworkTransport;

  /// <summary>
  /// つながっているプレイヤー（PC）の番号。抜けた番号は使い回さない
  /// </summary>
  using ClientId = uint32_t;

  inline constexpr ClientId kServerClientId = 0;  ///< サーバー。ホストのプレイヤーの番号でもある

  /// <summary>
  /// 通信でつないで一緒に遊ぶための入口。1 人がホスト（サーバーも兼ねる）になり、他の人がクライアントとして参加する。
  /// ゲームの進行を決めるのはサーバーで、クライアントには Network Object の付いた Actor の生成・削除・値・位置と、シーンの切り替えが届く。
  /// 既定の動きは Unity の Netcode for GameObjects に合わせてある
  /// </summary>
  class TAKO_API NetworkManager {
  public: //定数
    static constexpr uint16_t kDefaultPort       = 7777;
    static constexpr uint32_t kDefaultMaxPlayers = 4;

    // BaseScene::SendEvent で送る知らせ。Component::Subscribe で受け取る
    static constexpr const char* kClientConnectedEvent    = "NetworkClientConnected";     ///< サーバーに届く。他のプレイヤーが入った（値は ClientId）。前から居る人は GetClientIds で分かる
    static constexpr const char* kClientDisconnectedEvent = "NetworkClientDisconnected";  ///< サーバーに届く。他のプレイヤーが抜けた（値は ClientId）
    static constexpr const char* kDisconnectedEvent       = "NetworkDisconnected";        ///< クライアントに届く。サーバーとの接続が終わった（値は DisconnectReason）。部屋を作れなかったホストにも届く

  public: //構造体
    enum class Mode : uint8_t {
      Offline,  ///< つないでいない。1 人用のゲームと同じ
      Server,   ///< サーバーだけ（この PC にプレイヤーは居ない）
      Host,     ///< サーバーとプレイヤーを兼ねる
      Client,
    };

    enum class DisconnectReason : uint8_t {
      None,
      ConnectFailed,    ///< サーバーが見つからないか、部屋を作れない
      VersionMismatch,  ///< ゲームの版が違う
      ServerFull,
      Kicked,           ///< サーバーが切った
      ConnectionLost,   ///< サーバーが終わったか、回線が切れた
      SceneNotFound,    ///< サーバーのシーンが、この PC に無い
    };

    struct ClientInfo {
      ClientId id            = kServerClientId;
      float    roundTripMs   = 0.0f;   ///< 送ってから返ってくるまでの時間（ミリ秒）
      bool     isSceneLoaded = false;  ///< サーバーと同じシーンを読み終えている
      float    silentSeconds = 0.0f;   ///< 最後に何か届いてからの秒数。相手の通信が止まると増えていく
    };

    /// <summary>
    /// 直前の 1 秒に送受信したバイト数（ENet や UDP のヘッダーは入らない）
    /// </summary>
    struct Traffic {
      uint32_t sentBytes     = 0;
      uint32_t receivedBytes = 0;
    };

  private: //構造体
    struct Impl;

  private: //シングルトン設定
    static std::unique_ptr<NetworkManager> instance_;
    struct Token {};  ///< 外部からの直接生成を防ぐ生成キー
    ~NetworkManager();

    friend struct std::default_delete<NetworkManager>;

  public:
    explicit NetworkManager(Token);
    NetworkManager(const NetworkManager&) = delete;
    NetworkManager& operator=(const NetworkManager&) = delete;

  public: //メンバー関数
    static NetworkManager* GetInstance();

    /// <summary>
    /// ホストになる（サーバーも兼ねて、自分も遊ぶ）。今のシーンのまま始まり、参加した人は同じシーンに来る
    /// </summary>
    /// <param name="listenAddress">待ち受けるこの PC の IP アドレス。空なら全部、"127.0.0.1" なら同じ PC からだけつなげる</param>
    /// <returns>Play 中でないか、もうつないでいるか、ポートを使えなければ false</returns>
    bool StartHost(uint16_t port = kDefaultPort, const std::string& listenAddress = {});

    /// <summary>
    /// 渡した通信路で、ホストになる（部屋を作る通信路など、IP アドレスを使わないとき）。部屋を作れなければ kDisconnectedEvent が届く
    /// </summary>
    /// <returns>Play 中でないか、もうつないでいれば false</returns>
    bool StartHost(std::unique_ptr<NetworkTransport> transport);

    /// <summary>
    /// サーバーだけになる（この PC にはプレイヤーが居ない）
    /// </summary>
    bool StartServer(uint16_t port = kDefaultPort, const std::string& listenAddress = {});

    /// <summary>
    /// address のホストに参加し始める。つながると、ホストと同じシーンに切り替わる。つながらなければ kDisconnectedEvent が届く
    /// </summary>
    /// <returns>Play 中でないか、もうつないでいるか、アドレスが分からなければ false</returns>
    bool StartClient(const std::string& address, uint16_t port = kDefaultPort);

    /// <summary>
    /// 渡した通信路で、参加し始める
    /// </summary>
    /// <returns>Play 中でないか、もうつないでいれば false</returns>
    bool StartClient(std::unique_ptr<NetworkTransport> transport);

    /// <summary>
    /// 通信をやめる。ホストがやめると、全員が切れる。今のシーンは残るので、続けてタイトルなどのシーンへ切り替える
    /// </summary>
    void Shutdown();

    /// <summary>
    /// プレイヤーを 1 人切る（サーバーだけ）
    /// </summary>
    void DisconnectClient(ClientId client);

    //=====================================
    //TakoFramework が呼ぶ
    //=====================================
    /// <summary>
    /// 起動の引数に --host・--server・--join があれば、通信を始める。「--join=192.168.0.2:7777」のように、アドレスとポートを付けられる
    /// </summary>
    void StartFromCommandLine();

    /// <summary>
    /// 届いた物を反映し、他の PC で動いている物を進める。毎フレーム、シーンの更新の前に呼ぶ（一時停止中も。止めると切れる）
    /// </summary>
    void Receive();

    /// <summary>
    /// 変わった物を送る。毎フレーム、シーンの更新の後に呼ぶ
    /// </summary>
    void Send();

    void Finalize();

    //=====================================
    //NetworkObjectComponent が呼ぶ
    //=====================================
    void Register(NetworkObjectComponent* object);

    void Unregister(NetworkObjectComponent* object);

    /// <summary>
    /// 次の Send で、RPC のメッセージを送る
    /// </summary>
    /// <param name="client">サーバーが送る相手。kServerClientId なら全員。クライアントからは、いつもサーバーへ送る</param>
    void QueueRpc(ClientId client, std::span<const uint8_t> message);

    //=====================================
    //Setter
    //=====================================
    /// <summary>
    /// ホストも数えた、遊べる人数。次の StartHost から効く
    /// </summary>
    void SetMaxPlayers(uint32_t maxPlayers);

    /// <summary>
    /// 悪い回線を再現する（開発用）。この PC に届く物を遅らせ、位置などの「落ちてもよい」物を捨てる。往復の遅れは、両方の PC の値の合計になる
    /// </summary>
    /// <param name="latencyMs">片道の遅れ（ミリ秒）</param>
    /// <param name="lossRate">捨てる割合（0〜1）</param>
    void SetSimulatedConditions(float latencyMs, float lossRate);

    //=====================================
    //Getter
    //=====================================
    Mode GetMode() const;

    bool IsOffline() const { return GetMode() == Mode::Offline; }

    /// <summary>
    /// サーバーなら true（ホストも。オフラインでは false）
    /// </summary>
    bool IsServer() const { return GetMode() == Mode::Server || GetMode() == Mode::Host; }

    bool IsHost() const { return GetMode() == Mode::Host; }

    /// <summary>
    /// プレイヤーが居れば true（ホストも。オフラインでは false）
    /// </summary>
    bool IsClient() const { return GetMode() == Mode::Client || GetMode() == Mode::Host; }

    /// <summary>
    /// ゲームの進行を決めてよければ true（サーバーか、オフライン）。敵を出す・ダメージを与えるなどの処理は、これが true のときだけ行う
    /// </summary>
    bool HasAuthority() const { return GetMode() != Mode::Client; }

    /// <summary>
    /// クライアントとして、サーバーに受け入れられている
    /// </summary>
    bool IsConnected() const;

    /// <summary>
    /// この PC のプレイヤーの番号。オフラインでは 0
    /// </summary>
    ClientId GetLocalClientId() const;

    /// <summary>
    /// 参加しているプレイヤーの番号（サーバーとオフラインだけ。ホストは自分の 0 も入り、オフラインでは 0 だけ）
    /// </summary>
    std::vector<ClientId> GetClientIds() const;

    /// <summary>
    /// 通信でつながっている相手（クライアントでは、サーバーの 1 件）
    /// </summary>
    std::vector<ClientInfo> GetConnections() const;

    /// <summary>
    /// 参加する人に教える部屋番号。部屋を使わない通信路と、部屋がまだできていない間は空
    /// </summary>
    std::string GetRoomCode() const;

    Traffic GetTraffic() const;

    uint32_t GetMaxPlayers() const;

    /// <summary>
    /// 前に、クライアントの接続が終わった理由
    /// </summary>
    DisconnectReason GetLastDisconnectReason() const;

    static const char* ToString(DisconnectReason reason);

    /// <summary>
    /// 同期している Network Object の数
    /// </summary>
    size_t GetObjectCount() const;

    float GetSimulatedLatencyMs() const;

    float GetSimulatedLossRate() const;

    /// <summary>
    /// この PC で SceneManager::ChangeScene を使ってよければ true（クライアントは、サーバーに付いていくだけ）
    /// </summary>
    bool CanChangeScene() const;

  private: //メンバー変数
    std::unique_ptr<Impl> impl_;
  };

} // namespace Tako
