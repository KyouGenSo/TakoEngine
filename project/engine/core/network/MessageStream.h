#pragma once
#include "ByteStream.h"
#include "NetworkTransport.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace Tako {

  /// <summary>
  /// 必ず届く通信路の上で、好きな長さのメッセージを送る。小さい物は 1 つのパケットにまとめ、大きい物は何回かに分ける。
  /// 送った順に全部届くので、切れ目のない 1 本のバイト列とみなし、先頭に長さを付けて並べる
  /// </summary>
  class MessageStream {
  public: //定数
    static constexpr size_t kMaxMessageSize = 256 * 1024;  ///< 相手の言うままにメモリーを取らないための上限

  public: //メンバー関数
    /// <summary>
    /// 送る列に足す
    /// </summary>
    /// <returns>kMaxMessageSize より長ければ、足さずに false</returns>
    bool Add(std::span<const uint8_t> message)
    {
      if (message.size() > kMaxMessageSize) {
        return false;
      }
      outgoing_.Write(static_cast<uint32_t>(message.size()));
      outgoing_.WriteBytes(message);
      return true;
    }

    /// <summary>
    /// 溜まった分を、NetworkTransport::kMaxPacketSize までに分けて send に渡す
    /// </summary>
    template<class Send>
    void Flush(Send&& send)
    {
      std::span<const uint8_t> rest = outgoing_.GetBytes();
      while (!rest.empty()) {
        const size_t size = (std::min)(rest.size(), NetworkTransport::kMaxPacketSize);
        send(rest.first(size));
        rest = rest.subspan(size);
      }
      outgoing_.Clear();
    }

    /// <summary>
    /// 届いたパケットを、受け取る列に足す
    /// </summary>
    void Receive(std::span<const uint8_t> packet)
    {
      incoming_.erase(incoming_.begin(), incoming_.begin() + static_cast<ptrdiff_t>(readPosition_));
      readPosition_ = 0;
      incoming_.insert(incoming_.end(), packet.begin(), packet.end());
    }

    /// <summary>
    /// 全部届いたメッセージを、順に 1 つ取り出す
    /// </summary>
    /// <returns>まだ届いていなければ nullopt</returns>
    std::optional<std::vector<uint8_t>> TakeNext()
    {
      const std::span<const uint8_t> rest = std::span<const uint8_t>(incoming_).subspan(readPosition_);
      if (isBroken_ || rest.size() < sizeof(uint32_t)) {
        return std::nullopt;
      }
      const size_t size = ByteReader(rest).Read<uint32_t>();
      if (size > kMaxMessageSize) {
        isBroken_ = true;
        return std::nullopt;
      }
      if (rest.size() - sizeof(uint32_t) < size) {
        return std::nullopt;
      }
      const std::span<const uint8_t> message = rest.subspan(sizeof(uint32_t), size);
      readPosition_ += sizeof(uint32_t) + size;
      return std::vector<uint8_t>(message.begin(), message.end());
    }

    //=====================================
    //Getter
    //=====================================
    /// <summary>
    /// 相手が、あり得ない長さを書いてきた。続きは読めないので、切るしかない
    /// </summary>
    bool IsBroken() const { return isBroken_; }

  private: //メンバー変数
    ByteWriter           outgoing_;
    std::vector<uint8_t> incoming_;
    size_t               readPosition_ = 0;  ///< incoming_ の、ここまで取り出した
    bool                 isBroken_     = false;
  };

} // namespace Tako
