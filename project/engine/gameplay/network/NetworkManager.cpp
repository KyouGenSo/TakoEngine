#include "NetworkManager.h"
#include "Actor.h"
#include "BaseScene.h"
#include "BinaryPropertyVisitor.h"
#include "ByteStream.h"
#include "EnetTransport.h"
#include "FrameTimer.h"
#include "Hash.h"
#include "Logger.h"
#include "MessageStream.h"
#include "NetworkCharacterComponent.h"
#include "NetworkObjectComponent.h"
#include "NetworkTransformComponent.h"
#include "SceneManager.h"
#include "Script.h"
#include "StringUtility.h"
#include "TypeRegistry.h"

#include <Windows.h>
#include <shellapi.h>

#include <algorithm>
#include <any>
#include <array>
#include <charconv>
#include <chrono>
#include <deque>
#include <limits>
#include <optional>
#include <random>
#include <utility>

#pragma comment(lib, "shell32.lib")

namespace Tako {

  namespace {

    using PeerId = NetworkTransport::PeerId;

    /// <summary>
    /// メッセージの種類。先頭の 1 バイトに入る。並びか中身を変えたら、kProtocolVersion を増やす
    /// </summary>
    enum class MessageType : uint8_t {
      //クライアント → サーバー
      Hello,        ///< 版の照合
      SceneLoaded,  ///< LoadScene のシーンを読み終えた
      Inputs,       ///< Network Character の入力（落ちてもよい）
      //サーバー → クライアント
      Welcome,      ///< 受け入れた。プレイヤーの番号が入る
      Kick,         ///< これから切る。理由が入る
      LoadScene,
      Spawn,
      SceneSynced,  ///< シーンの全部の Network Object を送り終えた
      Despawn,
      Values,       ///< TPROPERTY(Replicated)
      Owner,
      Result,       ///< Network Character を動かした結果（落ちてもよい）
      //両方
      Rpc,
      Transforms,   ///< Network Transform。止まったときの値だけ、必ず届ける
      Ping,         ///< 落ちてもよい
      Pong,         ///< 落ちてもよい
    };

    constexpr uint32_t kMagic               = 0x4F4B4154;  // "TAKO"
    constexpr uint32_t kProtocolVersion     = 1;
    constexpr ClientId kNoClientId          = (std::numeric_limits<ClientId>::max)();
    constexpr uint32_t kSparePeers          = 4;     // 満員を知らせてから切れるよう、遊べる人数より多く受け付ける
    constexpr double   kHandshakeTimeout    = 10.0;  // サーバー：つながってから、受け入れるまで（秒）
    // 応答が無いときに、切れたとみなすまで（秒）。シーンの読み込みで止まっている相手を切らない長さ。普通に終わった相手は、終わりの知らせが来るのですぐ分かる
    // ponytail: 落ちた相手に気付くまで 15 秒かかる。短くするなら、通信をゲームの更新とは別のスレッドで回す
    constexpr double   kSilenceTimeout      = 15.0;
    constexpr double   kMaxCountedFrame     = 0.1;   // 上の 2 つの時間に入れる、1 フレームの長さの上限（秒）。シーンの読み込みなどで止まっている間は、返事を受け取れない
    constexpr double   kPingInterval        = 0.5;
    constexpr float    kPingSmoothing       = 0.2f;
    constexpr double   kMaxRoundTrip        = 60.0;  // （秒）
    constexpr size_t   kTransformHeaderSize = 24;    // 位置 1 件の前に付く、Actor の ID などの最大のバイト数

    using Clock = std::chrono::steady_clock;

    /// <summary>
    /// この PC の時計（秒）。ゲームの時間の速さや一時停止に左右されない
    /// </summary>
    double Now()
    {
      static const Clock::time_point start = Clock::now();
      return std::chrono::duration<double>(Clock::now() - start).count();
    }

    /// <summary>
    /// 値の並びがずれたままつながると、違うプロパティに値が入る。型の一覧と、スクリプトの Replicated の並びが同じかを、つなぐときに確かめる
    /// ponytail: RPC の引数の中身は入らない。引数だけを変えた版どうしは、つながった後で「読めない」ログが出る
    /// </summary>
    uint64_t ComputeVersionHash()
    {
      Fnv1aHasher         hasher;
      const TypeRegistry* registry = TypeRegistry::GetInstance();
      hasher.Add(kProtocolVersion);
      for (const std::string& name : registry->GetTypeNames()) {
        const TypeInfo* type = registry->Find(name);
        if (!type || !type->IsChildOf(Script::StaticType())) {
          continue;
        }
        hasher.Add(std::string_view(name));
        if (const std::unique_ptr<TObject> object = registry->Create(name)) {
          ByteWriter         bytes;
          BinaryWriteVisitor visitor(bytes, kPropReplicated);
          object->Reflect(visitor);
          for (const BinaryWriteVisitor::Property& property : visitor.GetProperties()) {
            hasher.Add(std::string_view(property.key));
            hasher.Add(property.end);
          }
        }
      }
      return hasher.Get();
    }

    /// <summary>
    /// 「アドレス」「アドレス:ポート」「:ポート」を分ける。無い方は、渡した値のまま
    /// </summary>
    void ParseAddress(std::string_view text, std::string& address, uint16_t& port)
    {
      const size_t colon = text.rfind(':');
      if (const std::string_view host = text.substr(0, colon); !host.empty()) {
        address = host;
      }
      if (colon != std::string_view::npos) {
        const std::string_view number = text.substr(colon + 1);
        std::from_chars(number.data(), number.data() + number.size(), port);
      }
    }

  } // namespace

  struct NetworkManager::Impl {
    /// <summary>
    /// つながっている相手 1 人。クライアントでは、サーバーの 1 件だけ
    /// </summary>
    struct Connection {
      PeerId        peer          = 0;
      ClientId      id            = kServerClientId;
      double        handshakeTime = 0.0;    ///< サーバー：つながってから、受け入れるまでに経った時間（秒）
      double        silentTime    = 0.0;    ///< 受け入れた後、何も届いていない時間（秒）
      float         roundTripMs   = 0.0f;
      uint32_t      loadedEpoch   = 0;      ///< サーバー：この人が読み終えたシーン。epoch と同じ間だけ、Actor のことを送る
      bool          isAccepted    = false;
      bool          needsFullSync = false;  ///< サーバー：シーンを読み終えたばかりで、まだ何も送っていない
      MessageStream stream;
    };

    struct DelayedEvent {
      double                  time;
      NetworkTransport::Event event;
    };

    struct QueuedRpc {
      ClientId             client;
      std::vector<uint8_t> message;
    };

    std::unique_ptr<NetworkTransport>     transport;
    Mode                                  mode                 = Mode::Offline;
    ClientId                              localClientId        = kServerClientId;
    ClientId                              nextClientId         = 1;
    uint32_t                              maxPlayers           = kDefaultMaxPlayers;
    uint64_t                              versionHash          = 0;
    double                                connectingTime       = 0.0;                      ///< クライアント：つなぎ始めてから、受け入れられるまでに経った時間（秒）
    double                                lastReceiveTime      = 0.0;
    std::vector<Connection>               connections;
    std::vector<NetworkObjectComponent*>  objects;                                         ///< 登録した順（親が子より先）。オフラインの間も持つ
    std::vector<ActorId>                  despawnedIds;
    std::vector<QueuedRpc>                queuedRpcs;
    DisconnectReason                      lastDisconnectReason = DisconnectReason::None;

    //シーン。サーバーで切り替わるたびに epoch が増え、前のシーンの物が遅れて届いても混ざらない
    uint32_t                              epoch                = 0;
    uint32_t                              sceneSerial          = 0;                        ///< サーバー：最後に知らせたシーン。クライアント：読み込みを始めたときのシーン
    std::string                           serverSceneName;
    bool                                  isSceneLoading       = false;
    bool                                  isSceneReady         = false;                    ///< クライアント：サーバーと同じシーンに居る
    bool                                  isApplyingScene      = false;

    double                                nextSendTime         = 0.0;
    double                                nextPingTime         = 0.0;

    //悪い回線の再現。必ず届く物は順番を守り、落ちてもよい物と互いに待たない
    std::array<std::deque<DelayedEvent>, 2> delayedEvents;
    float                                 latencyMs            = 0.0f;
    float                                 lossRate             = 0.0f;

    Traffic                               traffic;
    Traffic                               trafficCounter;
    double                                nextTrafficTime      = 0.0;

    //受け取っている途中で Shutdown されたら、終わってから止める
    bool                                  isBusy               = false;
    std::optional<DisconnectReason>       shutdownRequest;

    bool IsServer() const { return mode == Mode::Server || mode == Mode::Host; }

    /// <summary>
    /// サーバー：Actor のことを送ってよい相手か
    /// </summary>
    bool IsReady(const Connection& connection) const { return connection.isAccepted && connection.loadedEpoch == epoch; }

    Connection* FindConnection(PeerId peer)
    {
      const auto found = std::ranges::find(connections, peer, &Connection::peer);
      return found != connections.end() ? &*found : nullptr;
    }

    NetworkObjectComponent* FindObject(ActorId id) const
    {
      const auto found = std::ranges::find_if(objects, [id](const NetworkObjectComponent* object) { return object->GetOwner()->GetId() == id; });
      return found != objects.end() ? *found : nullptr;
    }

    void SendReliable(Connection& connection, const ByteWriter& message)
    {
      if (!connection.stream.Add(message.GetBytes())) {
        Logger::Log("NetworkManager: a message of %zu bytes is too large and was not sent (max %zu)\n", message.GetSize(), MessageStream::kMaxMessageSize);
      }
    }

    void SendPacket(PeerId peer, std::span<const uint8_t> data, bool isReliable)
    {
      transport->Send(peer, data, isReliable);
      trafficCounter.sentBytes += static_cast<uint32_t>(data.size());
    }

    void FlushStream(Connection& connection)
    {
      connection.stream.Flush([this, &connection](std::span<const uint8_t> packet) { SendPacket(connection.peer, packet, true); });
    }

    /// <summary>
    /// Actor のことを送ってよい全員（クライアントならサーバー）へ送る
    /// </summary>
    void Broadcast(const ByteWriter& message, bool isReliable, PeerId except = 0)
    {
      for (Connection& connection : connections) {
        if (connection.peer == except || !(IsServer() ? IsReady(connection) : isSceneReady)) {
          continue;
        }
        if (isReliable) {
          SendReliable(connection, message);
        } else {
          SendPacket(connection.peer, message.GetBytes(), false);
        }
      }
    }

    static void NotifyScene(const char* name, const std::any& payload)
    {
      if (BaseScene* scene = SceneManager::GetInstance()->GetCurrentScene()) {
        scene->SendEvent(name, payload);
      }
    }

    bool Start(std::unique_ptr<NetworkTransport> newTransport, Mode newMode);
    void Stop(DisconnectReason reason);

    void Delay(NetworkTransport::Event event, double now);
    void HandleEvent(const NetworkTransport::Event& event);
    void HandleFromClient(Connection& connection, MessageType type, ByteReader& in, bool isReliable);
    void HandleFromServer(Connection& connection, MessageType type, ByteReader& in, bool isReliable);
    void HandleHello(Connection& connection, ByteReader& in);
    void HandlePing(Connection& connection, MessageType type, ByteReader& in);
    void HandleTransforms(const Connection& connection, ByteReader& in, bool isReliable);

    /// <summary>
    /// 理由を知らせてから切る
    /// </summary>
    void Drop(PeerId peer, DisconnectReason reason);

    /// <summary>
    /// サーバー：相手の一覧から外し、その人の Actor を片付ける
    /// </summary>
    void RemoveConnection(PeerId peer);

    void SendLoadScene(Connection& connection);

    /// <summary>
    /// クライアント：サーバーのシーンへの切り替えを進める
    /// </summary>
    void UpdateClientScene();

    void UpdateTransforms(double now);

    void SendServerChanges(bool isSendTick);
    void SendRpcs();
    void SendTransforms(double now);
    void SendCharacters(bool isSendTick);
    void SendPings(double now);
  };

  std::unique_ptr<NetworkManager> NetworkManager::instance_ = nullptr;

  NetworkManager* NetworkManager::GetInstance()
  {
    if (!instance_) {
      instance_ = std::make_unique<NetworkManager>(Token{});
    }
    return instance_.get();
  }

  NetworkManager::NetworkManager(Token) : impl_(std::make_unique<Impl>()) {}

  NetworkManager::~NetworkManager() = default;

  bool NetworkManager::StartHost(uint16_t port, const std::string& listenAddress)
  {
    return impl_->Start(impl_->transport ? nullptr : EnetTransport::Listen(listenAddress, port, impl_->maxPlayers + kSparePeers), Mode::Host);
  }

  bool NetworkManager::StartHost(std::unique_ptr<NetworkTransport> transport)
  {
    return impl_->Start(std::move(transport), Mode::Host);
  }

  bool NetworkManager::StartServer(uint16_t port, const std::string& listenAddress)
  {
    return impl_->Start(impl_->transport ? nullptr : EnetTransport::Listen(listenAddress, port, impl_->maxPlayers + kSparePeers), Mode::Server);
  }

  bool NetworkManager::StartClient(const std::string& address, uint16_t port)
  {
    return impl_->Start(impl_->transport ? nullptr : EnetTransport::Connect(address, port), Mode::Client);
  }

  bool NetworkManager::StartClient(std::unique_ptr<NetworkTransport> transport)
  {
    return impl_->Start(std::move(transport), Mode::Client);
  }

  void NetworkManager::Shutdown()
  {
    if (impl_->isBusy) {
      impl_->shutdownRequest = DisconnectReason::None;
    } else {
      impl_->Stop(DisconnectReason::None);
    }
  }

  void NetworkManager::DisconnectClient(ClientId client)
  {
    const auto found = std::ranges::find(impl_->connections, client, &Impl::Connection::id);
    if (impl_->IsServer() && found != impl_->connections.end() && found->isAccepted) {
      impl_->Drop(found->peer, DisconnectReason::Kicked);
    }
  }

  void NetworkManager::StartFromCommandLine()
  {
    int          count     = 0;
    LPWSTR* const arguments = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!arguments) {
      return;
    }
    for (int i = 1; i < count; ++i) {
      const std::string argument  = StringUtility::ConvertString(arguments[i]);
      const size_t      separator = argument.find('=');
      const std::string option    = argument.substr(0, separator);
      if (option != "--host" && option != "--server" && option != "--join") {
        continue;
      }
      std::string address = option == "--join" ? "127.0.0.1" : "";
      uint16_t    port    = kDefaultPort;
      if (separator != std::string::npos) {
        ParseAddress(std::string_view(argument).substr(separator + 1), address, port);
      }
      if (option == "--join") {
        StartClient(address, port);
      } else if (option == "--host") {
        StartHost(port, address);
      } else {
        StartServer(port, address);
      }
      break;
    }
    LocalFree(arguments);
  }

  void NetworkManager::Receive()
  {
    Impl& impl = *impl_;
    if (!impl.transport) {
      return;
    }
    const double                         now     = Now();
    const double                         elapsed = (std::min)(now - impl.lastReceiveTime, kMaxCountedFrame);
    std::vector<NetworkTransport::Event> events;
    impl.lastReceiveTime = now;
    impl.transport->Poll(events);
    for (NetworkTransport::Event& event : events) {
      if (Impl::Connection* connection = impl.FindConnection(event.peer)) {
        connection->silentTime = 0.0;
      }
      impl.Delay(std::move(event), now);
    }

    impl.isBusy = true;
    for (std::deque<Impl::DelayedEvent>& queue : impl.delayedEvents) {
      while (!queue.empty() && queue.front().time <= now && !impl.shutdownRequest) {
        const NetworkTransport::Event event = std::move(queue.front().event);
        queue.pop_front();
        impl.HandleEvent(event);
      }
    }
    if (!impl.shutdownRequest) {
      impl.UpdateClientScene();
    }
    impl.isBusy = false;

    if (impl.mode == Mode::Client && impl.localClientId == kNoClientId) {
      impl.connectingTime += elapsed;
      if (impl.connectingTime > impl.transport->GetConnectTimeout() && !impl.shutdownRequest) {
        impl.shutdownRequest = DisconnectReason::ConnectFailed;
      }
    }
    // SendPings が送り続けるので、つながっていれば、何も届かないことはない
    const auto isSilent = [elapsed](Impl::Connection& connection) { return connection.isAccepted && (connection.silentTime += elapsed) > kSilenceTimeout; };
    if (const auto silent = std::ranges::find_if(impl.connections, isSilent); silent != impl.connections.end()) {
      if (impl.IsServer()) {
        const PeerId peer = silent->peer;
        impl.transport->Disconnect(peer);
        impl.RemoveConnection(peer);
      } else if (!impl.shutdownRequest) {
        impl.shutdownRequest = DisconnectReason::ConnectionLost;
      }
    }
    if (impl.shutdownRequest) {
      // シーンの切り替えの途中で kDisconnectedEvent を送ると、受け取ったスクリプトがタイトルなどへ切り替えられない（予約は 1 つだけ）
      if (*impl.shutdownRequest == DisconnectReason::None || !SceneManager::GetInstance()->IsChangingScene()) {
        impl.Stop(*std::exchange(impl.shutdownRequest, std::nullopt));
      }
      return;
    }
    if (impl.IsServer()) {
      const auto isLate = [elapsed](Impl::Connection& connection) { return !connection.isAccepted && (connection.handshakeTime += elapsed) > kHandshakeTimeout; };
      if (const auto late = std::ranges::find_if(impl.connections, isLate); late != impl.connections.end()) {
        impl.Drop(late->peer, DisconnectReason::Kicked);
      }
    }
    impl.UpdateTransforms(now);

    if (now >= impl.nextTrafficTime) {
      impl.nextTrafficTime = now + 1.0;
      impl.traffic         = std::exchange(impl.trafficCounter, {});
    }
  }

  void NetworkManager::Send()
  {
    Impl& impl = *impl_;
    if (!impl.transport) {
      return;
    }
    const double now        = Now();
    const bool   isSendTick = now >= impl.nextSendTime;
    if (isSendTick) {
      // 遅れた分を取り戻そうとして続けて送らない
      impl.nextSendTime = (std::max)(impl.nextSendTime + NetworkTransformComponent::kSendInterval, now);
    }
    if (impl.IsServer()) {
      impl.SendServerChanges(isSendTick);
    }
    // Actor を作るメッセージの後に送る（作ったフレームの RPC も届く）
    impl.SendRpcs();
    for (const ActorId id : std::exchange(impl.despawnedIds, {})) {
      ByteWriter message;
      message.Write(MessageType::Despawn);
      message.WriteVarUint(id);
      impl.Broadcast(message, true);
    }
    if (isSendTick) {
      impl.SendTransforms(now);
    }
    impl.SendCharacters(isSendTick);
    impl.SendPings(now);

    for (Impl::Connection& connection : impl.connections) {
      impl.FlushStream(connection);
    }
    impl.transport->Flush();
  }

  void NetworkManager::Finalize()
  {
    Shutdown();
    instance_.reset();
  }

  void NetworkManager::Register(NetworkObjectComponent* object)
  {
    Impl& impl = *impl_;
    if (std::ranges::find(impl.objects, object) != impl.objects.end()) {
      return;
    }
    if (impl.mode == Mode::Client && impl.isSceneReady && !object->IsSpawned()) {
      Logger::Log("NetworkManager: \"%s\" was created on a client, so other players cannot see it. Spawn it on the server\n", object->GetOwner()->GetName().c_str());
    }
    impl.objects.push_back(object);
  }

  void NetworkManager::Unregister(NetworkObjectComponent* object)
  {
    Impl& impl = *impl_;
    if (std::erase(impl.objects, object) != 0 && impl.IsServer() && object->IsSpawned()) {
      impl.despawnedIds.push_back(object->GetOwner()->GetId());
    }
  }

  void NetworkManager::QueueRpc(ClientId client, std::span<const uint8_t> message)
  {
    impl_->queuedRpcs.push_back({ client, { message.begin(), message.end() } });
  }

  void NetworkManager::SetMaxPlayers(uint32_t maxPlayers)
  {
    impl_->maxPlayers = (std::max)(maxPlayers, 1u);
  }

  void NetworkManager::SetSimulatedConditions(float latencyMs, float lossRate)
  {
    impl_->latencyMs = (std::max)(latencyMs, 0.0f);
    impl_->lossRate  = std::clamp(lossRate, 0.0f, 1.0f);
  }

  NetworkManager::Mode NetworkManager::GetMode() const
  {
    return impl_->mode;
  }

  bool NetworkManager::IsConnected() const
  {
    return impl_->mode == Mode::Client && impl_->localClientId != kNoClientId;
  }

  ClientId NetworkManager::GetLocalClientId() const
  {
    return impl_->localClientId;
  }

  std::vector<ClientId> NetworkManager::GetClientIds() const
  {
    std::vector<ClientId> ids;
    if (impl_->mode != Mode::Server) {
      ids.push_back(impl_->localClientId);
    }
    if (impl_->IsServer()) {
      for (const Impl::Connection& connection : impl_->connections) {
        if (connection.isAccepted) {
          ids.push_back(connection.id);
        }
      }
    }
    return ids;
  }

  std::vector<NetworkManager::ClientInfo> NetworkManager::GetConnections() const
  {
    std::vector<ClientInfo> infos;
    for (const Impl::Connection& connection : impl_->connections) {
      if (connection.isAccepted) {
        infos.push_back({ connection.id, connection.roundTripMs, impl_->IsServer() ? impl_->IsReady(connection) : impl_->isSceneReady, static_cast<float>(connection.silentTime) });
      }
    }
    return infos;
  }

  std::string NetworkManager::GetRoomCode() const
  {
    return impl_->transport ? impl_->transport->GetRoomCode() : std::string();
  }

  NetworkManager::Traffic NetworkManager::GetTraffic() const
  {
    return impl_->traffic;
  }

  uint32_t NetworkManager::GetMaxPlayers() const
  {
    return impl_->maxPlayers;
  }

  NetworkManager::DisconnectReason NetworkManager::GetLastDisconnectReason() const
  {
    return impl_->lastDisconnectReason;
  }

  const char* NetworkManager::ToString(DisconnectReason reason)
  {
    switch (reason) {
    case DisconnectReason::None:            return "None";
    case DisconnectReason::ConnectFailed:   return "The server was not found or the room could not be created";
    case DisconnectReason::VersionMismatch: return "The version of the game is different";
    case DisconnectReason::ServerFull:      return "The server is full";
    case DisconnectReason::Kicked:          return "Disconnected by the server";
    case DisconnectReason::ConnectionLost:  return "The connection to the server was lost";
    case DisconnectReason::SceneNotFound:   return "The scene of the server was not found";
    }
    return "Unknown";
  }

  size_t NetworkManager::GetObjectCount() const
  {
    return impl_->objects.size();
  }

  float NetworkManager::GetSimulatedLatencyMs() const
  {
    return impl_->latencyMs;
  }

  float NetworkManager::GetSimulatedLossRate() const
  {
    return impl_->lossRate;
  }

  bool NetworkManager::CanChangeScene() const
  {
    return impl_->mode != Mode::Client || impl_->isApplyingScene || impl_->shutdownRequest;
  }

  bool NetworkManager::Impl::Start(std::unique_ptr<NetworkTransport> newTransport, Mode newMode)
  {
    if (transport) {
      Logger::Log("NetworkManager: already started. Call Shutdown first\n");
      return false;
    }
    if (!SceneManager::GetInstance()->IsPlaying()) {
      Logger::Log("NetworkManager: networking can be started only in Play\n");
      return false;
    }
    if (!newTransport) {
      return false;
    }
    transport            = std::move(newTransport);
    mode                 = newMode;
    localClientId        = newMode == Mode::Client ? kNoClientId : kServerClientId;
    nextClientId         = 1;
    versionHash          = ComputeVersionHash();
    connectingTime       = 0.0;
    lastReceiveTime      = Now();
    nextSendTime         = lastReceiveTime;
    nextPingTime         = lastReceiveTime;
    nextTrafficTime      = lastReceiveTime + 1.0;
    traffic              = {};
    trafficCounter       = {};
    epoch                = newMode == Mode::Client ? 0 : 1;
    sceneSerial          = SceneManager::GetInstance()->GetSceneSerial();
    serverSceneName.clear();
    isSceneLoading       = false;
    isSceneReady         = false;
    lastDisconnectReason = DisconnectReason::None;
    Logger::Log("NetworkManager: started as %s\n", newMode == Mode::Client ? "a client" : newMode == Mode::Host ? "a host" : "a server");
    return true;
  }

  void NetworkManager::Impl::Stop(DisconnectReason reason)
  {
    if (!transport) {
      return;
    }
    // 残していくと、もう居ない人のキャラクターが、この PC の物として動き出す
    while (IsServer() && !connections.empty()) {
      RemoveConnection(connections.front().peer);
    }
    transport.reset();
    shutdownRequest.reset();
    mode           = Mode::Offline;
    localClientId  = kServerClientId;
    trafficCounter = {};
    traffic        = {};
    connections.clear();
    despawnedIds.clear();
    queuedRpcs.clear();
    for (std::deque<DelayedEvent>& queue : delayedEvents) {
      queue.clear();
    }
    for (NetworkObjectComponent* object : objects) {
      object->SetSpawned(false);
    }
    // 他の PC に任せていた Rigidbody などを、この PC で動かす物に戻す
    UpdateTransforms(Now());
    Logger::Log("NetworkManager: stopped (%s)\n", ToString(reason));
    if (reason != DisconnectReason::None) {
      lastDisconnectReason = reason;
      NotifyScene(kDisconnectedEvent, reason);
    }
  }

  void NetworkManager::Impl::Delay(NetworkTransport::Event event, double now)
  {
    static std::minstd_rand random{ std::random_device{}() };
    trafficCounter.receivedBytes += static_cast<uint32_t>(event.data.size());
    const bool   isLost  = std::uniform_real_distribution<float>(0.0f, 1.0f)(random) < lossRate;
    const double latency = latencyMs * 0.001;
    if (!event.isReliable) {
      if (!isLost) {
        delayedEvents[1].push_back({ now + latency, std::move(event) });
      }
      return;
    }
    // 必ず届く物は、落ちたことに気付いて送り直す分（1 往復）だけ遅れ、後の物もそれを待つ
    std::deque<DelayedEvent>& queue = delayedEvents[0];
    const double              time  = now + latency * (isLost ? 3.0 : 1.0);
    queue.push_back({ queue.empty() ? time : (std::max)(time, queue.back().time), std::move(event) });
  }

  void NetworkManager::Impl::HandleEvent(const NetworkTransport::Event& event)
  {
    switch (event.type) {
    case NetworkTransport::EventType::Connected: {
      Connection& connection = connections.emplace_back();
      connection.peer        = event.peer;
      if (mode == Mode::Client) {
        ByteWriter message;
        message.Write(MessageType::Hello);
        message.Write(kMagic);
        message.Write(versionHash);
        SendReliable(connection, message);
      }
      break;
    }
    case NetworkTransport::EventType::Disconnected:
      if (mode == Mode::Client) {
        shutdownRequest = localClientId == kNoClientId ? DisconnectReason::ConnectFailed : DisconnectReason::ConnectionLost;
      } else {
        RemoveConnection(event.peer);
      }
      break;
    case NetworkTransport::EventType::Failed:
      shutdownRequest = DisconnectReason::ConnectFailed;
      break;
    case NetworkTransport::EventType::Received: {
      const auto handle = [this, &event](std::span<const uint8_t> message) {
        Connection& connection = *FindConnection(event.peer);
        ByteReader  in(message);
        const auto  type = in.Read<MessageType>();
        if (mode == Mode::Client) {
          HandleFromServer(connection, type, in, event.isReliable);
        } else {
          HandleFromClient(connection, type, in, event.isReliable);
        }
      };
      if (!event.isReliable) {
        if (FindConnection(event.peer)) {
          handle(event.data);
        }
        break;
      }
      if (Connection* connection = FindConnection(event.peer)) {
        connection->stream.Receive(event.data);
      }
      // メッセージの処理の中で、相手が切られることがある
      while (!shutdownRequest) {
        Connection* connection = FindConnection(event.peer);
        if (!connection) {
          break;
        }
        const std::optional<std::vector<uint8_t>> message = connection->stream.TakeNext();
        if (message) {
          handle(*message);
          continue;
        }
        if (connection->stream.IsBroken()) {
          if (mode == Mode::Client) {
            shutdownRequest = DisconnectReason::ConnectionLost;
          } else {
            Drop(event.peer, DisconnectReason::Kicked);
          }
        }
        break;
      }
      break;
    }
    }
  }

  void NetworkManager::Impl::HandleFromClient(Connection& connection, MessageType type, ByteReader& in, bool isReliable)
  {
    if (!connection.isAccepted) {
      if (type == MessageType::Hello && isReliable) {
        HandleHello(connection, in);
      } else {
        Drop(connection.peer, DisconnectReason::Kicked);
      }
      return;
    }
    switch (type) {
    case MessageType::SceneLoaded:
      // 読んでいる間にサーバーのシーンがまた変わっていれば、次の知らせを待つ
      if (in.Read<uint32_t>() == epoch && in.IsValid()) {
        connection.loadedEpoch   = epoch;
        connection.needsFullSync = true;
      }
      break;
    case MessageType::Inputs: {
      const uint32_t          inputEpoch = in.Read<uint32_t>();
      NetworkObjectComponent* object     = FindObject(in.ReadVarUint());
      if (in.IsValid() && inputEpoch == epoch && object && object->GetOwnerClientId() == connection.id) {
        if (auto* character = object->GetOwner()->GetComponent<NetworkCharacterComponent>()) {
          character->ReadInputs(in);
        }
      }
      break;
    }
    case MessageType::Rpc: {
      NetworkObjectComponent* object = IsReady(connection) ? FindObject(in.ReadVarUint()) : nullptr;
      if (object && in.IsValid()) {
        object->ReceiveRpc(in.ReadBytes(in.GetRemaining()), connection.id, true);
      }
      break;
    }
    case MessageType::Transforms:
      HandleTransforms(connection, in, isReliable);
      break;
    case MessageType::Ping:
    case MessageType::Pong:
      HandlePing(connection, type, in);
      break;
    default:
      break;
    }
  }

  void NetworkManager::Impl::HandleFromServer(Connection& connection, MessageType type, ByteReader& in, bool isReliable)
  {
    BaseScene* scene = SceneManager::GetInstance()->GetCurrentScene();
    switch (type) {
    case MessageType::Welcome:
      localClientId         = in.Read<ClientId>();
      connection.isAccepted = true;
      Logger::Log("NetworkManager: joined as client %u\n", localClientId);
      return;
    case MessageType::Kick:
      shutdownRequest = in.Read<DisconnectReason>();
      return;
    case MessageType::LoadScene:
      epoch           = in.Read<uint32_t>();
      serverSceneName = in.ReadString();
      isSceneLoading  = false;
      isSceneReady    = false;
      return;
    case MessageType::Ping:
    case MessageType::Pong:
      HandlePing(connection, type, in);
      return;
    default:
      break;
    }

    // ここから先は、同じシーンに居る間だけの物
    if (!isSceneReady || !scene) {
      return;
    }
    switch (type) {
    case MessageType::Spawn:
      if (NetworkObjectComponent* object = NetworkObjectComponent::ReadSpawn(in, *scene); object && std::ranges::find(objects, object) == objects.end()) {
        objects.push_back(object);
      }
      break;
    case MessageType::SceneSynced:
      // シーンファイルにはあるが、サーバーではもう消えている物
      for (NetworkObjectComponent* object : objects) {
        if (!object->IsSpawned()) {
          scene->Destroy(object->GetOwner());
        }
      }
      break;
    case MessageType::Despawn:
      if (NetworkObjectComponent* object = FindObject(in.ReadVarUint())) {
        std::erase(objects, object);
        scene->Destroy(object->GetOwner());
      }
      break;
    case MessageType::Values:
      if (NetworkObjectComponent* object = FindObject(in.ReadVarUint())) {
        object->ReadChanges(in);
      }
      break;
    case MessageType::Owner:
      if (NetworkObjectComponent* object = FindObject(in.ReadVarUint())) {
        object->ApplyOwner(in.Read<ClientId>());
      }
      break;
    case MessageType::Rpc:
      if (NetworkObjectComponent* object = FindObject(in.ReadVarUint())) {
        object->ReceiveRpc(in.ReadBytes(in.GetRemaining()), kServerClientId, false);
      }
      break;
    case MessageType::Result: {
      const uint32_t          resultEpoch = in.Read<uint32_t>();
      NetworkObjectComponent* object      = FindObject(in.ReadVarUint());
      auto*                   character   = object && resultEpoch == epoch ? object->GetOwner()->GetComponent<NetworkCharacterComponent>() : nullptr;
      if (character) {
        character->ReadResult(in);
      }
      break;
    }
    case MessageType::Transforms:
      HandleTransforms(connection, in, isReliable);
      break;
    default:
      break;
    }
  }

  void NetworkManager::Impl::HandleHello(Connection& connection, ByteReader& in)
  {
    const uint32_t magic = in.Read<uint32_t>();
    const uint64_t hash  = in.Read<uint64_t>();
    if (!in.IsValid() || magic != kMagic || hash != versionHash) {
      Drop(connection.peer, DisconnectReason::VersionMismatch);
      return;
    }
    const size_t playerCount = static_cast<size_t>(std::ranges::count(connections, true, &Connection::isAccepted)) + (mode == Mode::Host ? 1 : 0);
    if (playerCount >= maxPlayers) {
      Drop(connection.peer, DisconnectReason::ServerFull);
      return;
    }
    connection.isAccepted = true;
    connection.id         = nextClientId++;
    ByteWriter message;
    message.Write(MessageType::Welcome);
    message.Write(connection.id);
    SendReliable(connection, message);
    if (SceneManager::GetInstance()->GetCurrentScene()) {
      SendLoadScene(connection);
    }
    Logger::Log("NetworkManager: client %u joined\n", connection.id);
    // 受け取った関数の中で connections が変わることがあるので、最後に呼ぶ
    NotifyScene(kClientConnectedEvent, ClientId{ connection.id });
  }

  void NetworkManager::Impl::HandlePing(Connection& connection, MessageType type, ByteReader& in)
  {
    const double time = in.Read<double>();
    if (!in.IsValid()) {
      return;
    }
    if (type == MessageType::Ping) {
      ByteWriter message;
      message.Write(MessageType::Pong);
      message.Write(time);
      SendPacket(connection.peer, message.GetBytes(), false);
      return;
    }
    // 相手が返してきた値なので、切れるまでの時間より長い物は使わない
    const double roundTrip = Now() - time;
    if (roundTrip < 0.0 || roundTrip > kMaxRoundTrip) {
      return;
    }
    const float roundTripMs = static_cast<float>(roundTrip * 1000.0);
    connection.roundTripMs += connection.roundTripMs > 0.0f ? (roundTripMs - connection.roundTripMs) * kPingSmoothing : roundTripMs;
  }

  void NetworkManager::Impl::HandleTransforms(const Connection& connection, ByteReader& in, bool isReliable)
  {
    const uint32_t packetEpoch = in.Read<uint32_t>();
    const double   time        = in.Read<double>();
    if (!in.IsValid() || packetEpoch != epoch || !(IsServer() ? IsReady(connection) : isSceneReady)) {
      return;
    }
    const double now = Now();
    ByteWriter   relay;
    relay.Write(MessageType::Transforms);
    relay.Write(packetEpoch);
    relay.Write(time);
    const size_t headerSize = relay.GetSize();
    while (in.GetRemaining() > 0) {
      const ActorId                  id    = in.ReadVarUint();
      const uint32_t                 index = static_cast<uint32_t>(in.ReadVarUint());
      const std::span<const uint8_t> bytes = in.ReadBytes(static_cast<size_t>(in.ReadVarUint()));
      if (!in.IsValid()) {
        break;
      }
      const NetworkObjectComponent* object    = FindObject(id);
      const Actor*                  actor     = object ? object->FindActor(index) : nullptr;
      auto*                         transform = actor && NetworkObjectComponent::FindFor(*actor) == object ? actor->GetComponent<NetworkTransformComponent>() : nullptr;
      if (!transform) {
        continue;
      }
      // クライアントが動かしてよいのは、自分が持ち主で、持ち主に任せてある物だけ
      const bool isAllowed = IsServer() ? transform->GetAuthority() == NetworkAuthority::Owner && object->GetOwnerClientId() == connection.id : !transform->HasAuthority();
      if (!isAllowed) {
        continue;
      }
      ByteReader value(bytes);
      transform->ReadChange(value, time, now);
      if (value.IsValid()) {
        relay.WriteVarUint(id);
        relay.WriteVarUint(index);
        relay.WriteVarUint(bytes.size());
        relay.WriteBytes(bytes);
      }
    }
    // 持ち主の動きを、他のクライアントへ渡す
    if (IsServer() && relay.GetSize() > headerSize) {
      Broadcast(relay, isReliable, connection.peer);
    }
  }

  void NetworkManager::Impl::Drop(PeerId peer, DisconnectReason reason)
  {
    Connection* connection = FindConnection(peer);
    if (!connection) {
      return;
    }
    Logger::Log("NetworkManager: dropped a client (%s)\n", ToString(reason));
    ByteWriter message;
    message.Write(MessageType::Kick);
    message.Write(reason);
    SendReliable(*connection, message);
    FlushStream(*connection);
    transport->Disconnect(peer);
    RemoveConnection(peer);
  }

  void NetworkManager::Impl::RemoveConnection(PeerId peer)
  {
    const Connection* connection = FindConnection(peer);
    if (!connection) {
      return;
    }
    const ClientId id          = connection->id;
    const bool     wasAccepted = connection->isAccepted;
    std::erase_if(connections, [peer](const Connection& other) { return other.peer == peer; });
    if (!wasAccepted) {
      return;
    }
    Logger::Log("NetworkManager: client %u left\n", id);
    for (NetworkObjectComponent* object : objects) {
      if (object->GetOwnerClientId() != id) {
        continue;
      }
      if (object->IsDestroyedWithOwner()) {
        object->GetOwner()->Destroy();
      } else {
        object->SetOwnerClientId(kServerClientId);
      }
    }
    NotifyScene(kClientDisconnectedEvent, id);
  }

  void NetworkManager::Impl::SendLoadScene(Connection& connection)
  {
    ByteWriter message;
    message.Write(MessageType::LoadScene);
    message.Write(epoch);
    message.WriteString(SceneManager::GetInstance()->GetCurrentSceneName());
    SendReliable(connection, message);
  }

  void NetworkManager::Impl::UpdateClientScene()
  {
    if (mode != Mode::Client || serverSceneName.empty() || isSceneReady) {
      return;
    }
    SceneManager* scenes = SceneManager::GetInstance();
    if (!isSceneLoading) {
      // 他の切り替えの途中なら、終わるのを待つ
      if (scenes->IsChangingScene()) {
        return;
      }
      isApplyingScene = true;
      scenes->ChangeScene(serverSceneName);
      isApplyingScene = false;
      if (!scenes->IsChangingScene()) {
        shutdownRequest = DisconnectReason::SceneNotFound;
        return;
      }
      isSceneLoading = true;
      sceneSerial    = scenes->GetSceneSerial();
      return;
    }
    if (scenes->GetSceneSerial() != sceneSerial) {
      isSceneLoading = false;
      isSceneReady   = true;
      ByteWriter message;
      message.Write(MessageType::SceneLoaded);
      message.Write(epoch);
      for (Connection& connection : connections) {
        SendReliable(connection, message);
      }
    }
  }

  void NetworkManager::Impl::UpdateTransforms(double now)
  {
    const bool isFrozen = FrameTimer::GetInstance()->IsFrozen();
    for (const NetworkObjectComponent* object : objects) {
      object->ForEachActor([now, isFrozen](uint32_t, Actor& actor) {
        if (auto* transform = actor.GetComponent<NetworkTransformComponent>()) {
          transform->UpdateAuthority();
          if (!isFrozen) {
            transform->Interpolate(now);
          }
        }
      });
    }
  }

  void NetworkManager::Impl::SendServerChanges(bool isSendTick)
  {
    SceneManager* scenes = SceneManager::GetInstance();
    if (scenes->GetSceneSerial() != sceneSerial) {
      sceneSerial = scenes->GetSceneSerial();
      ++epoch;
      // 前のシーンの物は、クライアントでもシーンごと消える
      despawnedIds.clear();
      queuedRpcs.clear();
      for (Connection& connection : connections) {
        if (connection.isAccepted) {
          SendLoadScene(connection);
        }
      }
    }

    for (NetworkObjectComponent* object : objects) {
      if (object->IsSpawned()) {
        continue;
      }
      object->PrepareSync();
      object->SetSpawned(true);
      object->TakeOwnerChange();
      ByteWriter message;
      message.Write(MessageType::Spawn);
      object->WriteSpawn(message);
      for (Connection& connection : connections) {
        if (IsReady(connection) && !connection.needsFullSync) {
          SendReliable(connection, message);
        }
      }
    }

    for (Connection& connection : connections) {
      if (!IsReady(connection) || !std::exchange(connection.needsFullSync, false)) {
        continue;
      }
      for (NetworkObjectComponent* object : objects) {
        ByteWriter message;
        message.Write(MessageType::Spawn);
        object->WriteSpawn(message);
        SendReliable(connection, message);
      }
      ByteWriter synced;
      synced.Write(MessageType::SceneSynced);
      SendReliable(connection, synced);
    }

    for (NetworkObjectComponent* object : objects) {
      if (object->TakeOwnerChange()) {
        ByteWriter message;
        message.Write(MessageType::Owner);
        message.WriteVarUint(object->GetOwner()->GetId());
        message.Write(object->GetOwnerClientId());
        Broadcast(message, true);
      }
      ByteWriter values;
      values.Write(MessageType::Values);
      if (isSendTick && object->WriteChanges(values)) {
        Broadcast(values, true);
      }
    }
  }

  void NetworkManager::Impl::SendRpcs()
  {
    for (const QueuedRpc& rpc : std::exchange(queuedRpcs, {})) {
      ByteWriter message;
      message.Write(MessageType::Rpc);
      message.WriteBytes(rpc.message);
      if (!IsServer() || rpc.client == kServerClientId) {
        Broadcast(message, true);
        continue;
      }
      const auto found = std::ranges::find(connections, rpc.client, &Connection::id);
      if (found != connections.end() && IsReady(*found)) {
        SendReliable(*found, message);
      }
    }
  }

  void NetworkManager::Impl::SendTransforms(double now)
  {
    const auto begin = [this, now](ByteWriter& batch) {
      batch.Clear();
      batch.Write(MessageType::Transforms);
      batch.Write(epoch);
      batch.Write(now);
    };
    ByteWriter moving;
    ByteWriter settled;
    begin(moving);
    begin(settled);
    const size_t headerSize = moving.GetSize();
    for (const NetworkObjectComponent* object : objects) {
      if (!object->IsSpawned()) {
        continue;
      }
      object->ForEachActor([&](uint32_t index, Actor& actor) {
        auto* transform = actor.GetComponent<NetworkTransformComponent>();
        if (!transform || !object->FindActor(index) || !transform->HasAuthority()) {
          return;
        }
        ByteWriter                              value;
        const NetworkTransformComponent::Change change = transform->WriteChange(value);
        if (change == NetworkTransformComponent::Change::None) {
          return;
        }
        const bool  isMoving = change == NetworkTransformComponent::Change::Moving;
        ByteWriter& batch    = isMoving ? moving : settled;
        if (isMoving && batch.GetSize() + value.GetSize() + kTransformHeaderSize > NetworkTransport::kMaxPacketSize) {
          Broadcast(batch, false);
          begin(batch);
        }
        batch.WriteVarUint(object->GetOwner()->GetId());
        batch.WriteVarUint(index);
        batch.WriteVarUint(value.GetSize());
        batch.WriteBytes(value.GetBytes());
      });
    }
    if (moving.GetSize() > headerSize) {
      Broadcast(moving, false);
    }
    if (settled.GetSize() > headerSize) {
      Broadcast(settled, true);
    }
  }

  void NetworkManager::Impl::SendCharacters(bool isSendTick)
  {
    if (IsServer() && !isSendTick) {
      return;
    }
    for (const NetworkObjectComponent* object : objects) {
      auto* character = object->GetOwner()->GetComponent<NetworkCharacterComponent>();
      if (!character || !object->IsSpawned()) {
        continue;
      }
      ByteWriter message;
      message.Write(IsServer() ? MessageType::Result : MessageType::Inputs);
      message.Write(epoch);
      message.WriteVarUint(object->GetOwner()->GetId());
      if (!IsServer()) {
        if (object->IsOwner() && character->WriteInputs(message)) {
          Broadcast(message, false);
        }
        continue;
      }
      const auto owner = std::ranges::find(connections, object->GetOwnerClientId(), &Connection::id);
      if (owner != connections.end() && IsReady(*owner) && character->WriteResult(message)) {
        SendPacket(owner->peer, message.GetBytes(), false);
      }
    }
  }

  void NetworkManager::Impl::SendPings(double now)
  {
    if (now < nextPingTime) {
      return;
    }
    nextPingTime = now + kPingInterval;
    ByteWriter message;
    message.Write(MessageType::Ping);
    message.Write(now);
    for (const Connection& connection : connections) {
      if (connection.isAccepted) {
        SendPacket(connection.peer, message.GetBytes(), false);
      }
    }
  }

} // namespace Tako
