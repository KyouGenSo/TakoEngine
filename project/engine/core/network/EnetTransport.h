#pragma once
#include "NetworkTransport.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct _ENetHost;
struct _ENetPeer;

namespace Tako {

  /// <summary>
  /// IP アドレスとポートを直接指定してつなぐ通信路（ENet、UDP）。同じ PC・LAN・ポートを開けたサーバー用で、暗号化はしない
  /// </summary>
  class EnetTransport final : public NetworkTransport {
  public: //メンバー関数
    ~EnetTransport() override;
    EnetTransport(const EnetTransport&) = delete;
    EnetTransport& operator=(const EnetTransport&) = delete;

    /// <summary>
    /// 接続を待ち受ける
    /// </summary>
    /// <param name="address">待ち受けるこの PC のアドレス。空なら全部</param>
    /// <returns>ポートを使えなければ nullptr</returns>
    static std::unique_ptr<EnetTransport> Listen(const std::string& address, uint16_t port, uint32_t maxPeers);

    /// <summary>
    /// address へつなぎ始める。結果は Poll が Connected か Disconnected で返す
    /// </summary>
    /// <returns>アドレスが分からなければ nullptr</returns>
    static std::unique_ptr<EnetTransport> Connect(const std::string& address, uint16_t port);

    void Poll(std::vector<Event>& events) override;

    void Send(PeerId peer, std::span<const uint8_t> data, bool isReliable) override;

    void Flush() override;

    void Disconnect(PeerId peer) override;

  private: //非公開関数
    EnetTransport();

    /// <summary>
    /// host_ を作った後の、共通の設定
    /// </summary>
    void SetUpHost();


    _ENetPeer* FindPeer(PeerId peer) const;

  private: //メンバー変数
    _ENetHost* host_       = nullptr;
    PeerId     nextPeerId_ = 1;
  };

} // namespace Tako
