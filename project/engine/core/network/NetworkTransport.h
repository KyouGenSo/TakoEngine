#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace Tako {

  /// <summary>
  /// つながった相手とパケットをやり取りする通信路。何を送るかは NetworkManager が決める。
  /// エンジンにあるのは、IP アドレスを直接指定する EnetTransport。他の通信路は、ゲームで作って NetworkManager に渡せる
  /// </summary>
  class NetworkTransport {
  public: //定数
    static constexpr size_t kMaxPacketSize = 1100;  ///< 1 回の Send で送れるバイト数。大きいデータは、送る側が分ける

  public: //構造体
    using PeerId = uint32_t;  ///< つながった相手の番号。切れた番号は使い回さない

    enum class EventType : uint8_t {
      Connected,
      Disconnected,  ///< つなげなかったときにも来る。何も届かなくなった相手は NetworkManager が切るので、時間を数えなくてよい
      Received,
      Failed,        ///< 通信路そのものが使えない（部屋を作れない・見つからないなど）
    };

    struct Event {
      EventType            type;
      PeerId               peer       = 0;
      bool                 isReliable = false;
      std::vector<uint8_t> data;
    };

  public: //メンバー関数
    virtual ~NetworkTransport() = default;

    /// <summary>
    /// 届いた物と、つながった・切れた相手を events に足す
    /// </summary>
    virtual void Poll(std::vector<Event>& events) = 0;

    /// <param name="isReliable">true なら、必ず、送った順に届く。false なら、届かないことがある</param>
    virtual void Send(PeerId peer, std::span<const uint8_t> data, bool isReliable) = 0;

    /// <summary>
    /// Send で溜めた分を、今すぐ送り出す
    /// </summary>
    virtual void Flush() = 0;

    /// <summary>
    /// 送りかけの物を送り終えてから切る
    /// </summary>
    virtual void Disconnect(PeerId peer) = 0;

    /// <summary>
    /// 参加する人に教える部屋番号
    /// </summary>
    /// <returns>部屋を使わない通信路と、部屋がまだできていない間は空</returns>
    virtual std::string GetRoomCode() const { return {}; }

    /// <summary>
    /// クライアントがつなぎ始めてから、諦めるまでの時間（秒）
    /// </summary>
    virtual double GetConnectTimeout() const { return 10.0; }
  };

} // namespace Tako
