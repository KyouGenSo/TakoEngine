#pragma once
#include "Vector3.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace Tako {

  /// <summary>
  /// 値を順に並べてバイト列にする（x64 の Windows だけなので、バイトの順は変えない）
  /// </summary>
  class ByteWriter {
  public: //メンバー関数
    template<class T>
      requires(std::is_arithmetic_v<T> || std::is_enum_v<T>)
    void Write(T value) { WriteBytes({ reinterpret_cast<const uint8_t*>(&value), sizeof(value) }); }

    /// <summary>
    /// 小さい数ほど短く書く（7 ビットごとに 1 バイト）
    /// </summary>
    void WriteVarUint(uint64_t value)
    {
      while (value >= 0x80) {
        bytes_.push_back(static_cast<uint8_t>(value | 0x80));
        value >>= 7;
      }
      bytes_.push_back(static_cast<uint8_t>(value));
    }

    void WriteBytes(std::span<const uint8_t> bytes) { bytes_.insert(bytes_.end(), bytes.begin(), bytes.end()); }

    void WriteString(std::string_view value)
    {
      WriteVarUint(value.size());
      WriteBytes({ reinterpret_cast<const uint8_t*>(value.data()), value.size() });
    }

    void WriteVector(const Vector3& value)
    {
      for (float component : { value.x, value.y, value.z }) { Write(component); }
    }

    void Clear() { bytes_.clear(); }

    //=====================================
    //Getter
    //=====================================
    std::span<const uint8_t> GetBytes() const { return bytes_; }

    size_t GetSize() const { return bytes_.size(); }

  private: //メンバー変数
    std::vector<uint8_t> bytes_;
  };

  /// <summary>
  /// ByteWriter の逆。中身は通信の相手が書いた物なので信用しない：足りない・おかしい値を読んだら IsValid が false になり、その後の値は全部 0 になる
  /// </summary>
  class ByteReader {
  private: //定数
    static constexpr float kMaxVectorComponent = 1.0e6f;

  public: //メンバー関数
    explicit ByteReader(std::span<const uint8_t> bytes) : bytes_(bytes) {}

    /// <summary>
    /// 値を 1 つ読む。無限大と NaN の float は、物理や配列の添字を壊すので受け取らない
    /// </summary>
    template<class T>
      requires(std::is_arithmetic_v<T> || std::is_enum_v<T>)
    T Read()
    {
      T                              value{};
      const std::span<const uint8_t> source = ReadBytes(sizeof(T));
      if (source.empty()) {
        return value;
      }
      if constexpr (std::is_same_v<T, bool>) {
        value = source[0] != 0;
      } else {
        std::memcpy(&value, source.data(), sizeof(T));
      }
      if constexpr (std::is_floating_point_v<T>) {
        if (!std::isfinite(value)) {
          Fail();
          return T{};
        }
      }
      return value;
    }

    uint64_t ReadVarUint()
    {
      uint64_t value = 0;
      for (uint32_t shift = 0; shift < 64; shift += 7) {
        const uint8_t byte = Read<uint8_t>();
        value |= static_cast<uint64_t>(byte & 0x7f) << shift;
        if ((byte & 0x80) == 0) {
          return isValid_ ? value : 0;
        }
      }
      Fail();
      return 0;
    }

    /// <returns>元のバイト列の一部（写さない）。足りなければ空</returns>
    std::span<const uint8_t> ReadBytes(size_t size)
    {
      if (!isValid_ || size > GetRemaining()) {
        Fail();
        return {};
      }
      const std::span<const uint8_t> read = bytes_.subspan(position_, size);
      position_ += size;
      return read;
    }

    std::string ReadString()
    {
      const std::span<const uint8_t> read = ReadBytes(static_cast<size_t>(ReadVarUint()));
      return { reinterpret_cast<const char*>(read.data()), read.size() };
    }

    /// <summary>
    /// 位置・速度・大きさを読む。けた違いに大きい値は、物理の計算を壊すので受け取らない
    /// </summary>
    Vector3 ReadVector()
    {
      Vector3 value{};
      for (float* component : { &value.x, &value.y, &value.z }) {
        *component = Read<float>();
        if (std::abs(*component) > kMaxVectorComponent) {
          Fail();
        }
      }
      return isValid_ ? value : Vector3{};
    }

    void Fail() { isValid_ = false; }

    //=====================================
    //Getter
    //=====================================
    bool IsValid() const { return isValid_; }

    size_t GetRemaining() const { return bytes_.size() - position_; }

  private: //メンバー変数
    std::span<const uint8_t> bytes_;
    size_t                   position_ = 0;
    bool                     isValid_  = true;
  };

} // namespace Tako
