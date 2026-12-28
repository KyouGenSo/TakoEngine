#include "EnetTransport.h"
#include "Logger.h"

#include <enet/enet.h>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "winmm.lib")

namespace Tako {

  namespace {

    enum Channel : enet_uint8 {
      kReliableChannel,
      kUnreliableChannel,
      kChannelCount,
    };

    // ENet の時間切れ（ミリ秒）。調べるのは届かなかった物を送り直すときだけで、その間隔は倍々に伸びて当てにならない。
    // 応答の無い相手は NetworkManager が切るので、それより先に働かない長さにする
    constexpr enet_uint32 kTimeoutMs = 60000;

    // 受け取る側が、相手の言うままにメモリーを取らないための上限
    constexpr size_t kMaxWaitingBytes = 4 * 1024 * 1024;

    NetworkTransport::PeerId ToPeerId(const ENetPeer* peer)
    {
      return static_cast<NetworkTransport::PeerId>(reinterpret_cast<uintptr_t>(peer->data));
    }

  } // namespace

  EnetTransport::EnetTransport()
  {
    enet_initialize();
  }

  EnetTransport::~EnetTransport()
  {
    if (host_) {
      for (size_t i = 0; i < host_->peerCount; ++i) {
        enet_peer_disconnect_now(&host_->peers[i], 0);
      }
      enet_host_destroy(host_);
    }
    enet_deinitialize();
  }

  std::unique_ptr<EnetTransport> EnetTransport::Listen(const std::string& address, uint16_t port, uint32_t maxPeers)
  {
    std::unique_ptr<EnetTransport> transport(new EnetTransport());
    ENetAddress                    local{ ENET_HOST_ANY, port };
    if (!address.empty() && enet_address_set_host(&local, address.c_str()) != 0) {
      Logger::Log("EnetTransport: the address \"%s\" was not found\n", address.c_str());
      return nullptr;
    }
    transport->host_ = enet_host_create(&local, maxPeers, kChannelCount, 0, 0);
    if (!transport->host_) {
      Logger::Log("EnetTransport: failed to listen on port %u (another program may be using it)\n", static_cast<uint32_t>(port));
      return nullptr;
    }
    transport->SetUpHost();
    return transport;
  }

  std::unique_ptr<EnetTransport> EnetTransport::Connect(const std::string& address, uint16_t port)
  {
    std::unique_ptr<EnetTransport> transport(new EnetTransport());
    ENetAddress                    remote{ 0, port };
    if (enet_address_set_host(&remote, address.c_str()) != 0) {
      Logger::Log("EnetTransport: the address \"%s\" was not found\n", address.c_str());
      return nullptr;
    }
    transport->host_ = enet_host_create(nullptr, 1, kChannelCount, 0, 0);
    if (!transport->host_ || !enet_host_connect(transport->host_, &remote, kChannelCount, 0)) {
      Logger::Log("EnetTransport: failed to start connecting to %s:%u\n", address.c_str(), static_cast<uint32_t>(port));
      return nullptr;
    }
    transport->SetUpHost();
    return transport;
  }

  void EnetTransport::SetUpHost()
  {
    host_->maximumPacketSize  = kMaxPacketSize;
    host_->maximumWaitingData = kMaxWaitingBytes;

  }

  void EnetTransport::Poll(std::vector<Event>& events)
  {
    ENetEvent event;
    while (enet_host_service(host_, &event, 0) > 0) {
      switch (event.type) {
      case ENET_EVENT_TYPE_CONNECT:
        event.peer->data = reinterpret_cast<void*>(static_cast<uintptr_t>(nextPeerId_));
        enet_peer_timeout(event.peer, 0, kTimeoutMs, kTimeoutMs);
        events.push_back({ EventType::Connected, nextPeerId_++, true, {} });
        break;
      case ENET_EVENT_TYPE_DISCONNECT:
        events.push_back({ EventType::Disconnected, ToPeerId(event.peer), true, {} });
        event.peer->data = nullptr;
        break;
      case ENET_EVENT_TYPE_RECEIVE:
        events.push_back({ EventType::Received, ToPeerId(event.peer), event.channelID == kReliableChannel,
          std::vector<uint8_t>(event.packet->data, event.packet->data + event.packet->dataLength) });
        enet_packet_destroy(event.packet);
        break;
      case ENET_EVENT_TYPE_NONE:
        break;
      }
    }
  }

  void EnetTransport::Send(PeerId peer, std::span<const uint8_t> data, bool isReliable)
  {
    ENetPeer* target = FindPeer(peer);
    if (!target) {
      return;
    }
    ENetPacket* packet = enet_packet_create(data.data(), data.size(), isReliable ? ENET_PACKET_FLAG_RELIABLE : 0);
    if (packet && enet_peer_send(target, isReliable ? kReliableChannel : kUnreliableChannel, packet) != 0) {
      enet_packet_destroy(packet);
    }
  }

  void EnetTransport::Flush()
  {
    enet_host_flush(host_);
  }

  void EnetTransport::Disconnect(PeerId peer)
  {
    if (ENetPeer* target = FindPeer(peer)) {
      enet_peer_disconnect_later(target, 0);
    }
  }


  _ENetPeer* EnetTransport::FindPeer(PeerId peer) const
  {
    for (size_t i = 0; peer != 0 && i < host_->peerCount; ++i) {
      if (ToPeerId(&host_->peers[i]) == peer) {
        return &host_->peers[i];
      }
    }
    return nullptr;
  }

} // namespace Tako
