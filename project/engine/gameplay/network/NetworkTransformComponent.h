#pragma once
#include "ByteStream.h"
#include "Component.h"
#include "Quaternion.h"
#include "RigidbodyComponent.h"
#include "Vector3.h"

#include <cstdint>
#include <deque>
#include <optional>

namespace Tako {

  class NetworkObjectComponent;

  /// <summary>
  /// 位置を決める PC
  /// </summary>
  TENUM()
  enum class NetworkAuthority : uint8_t {
    Server,  ///< サーバーが動かす。対戦や、当たりの結果が大事な物
    Owner,   ///< 持ち主の PC が動かす。操作の遅れが無く作りも簡単だが、持ち主のずるを止められない
  };

  /// <summary>
  /// Actor の位置・向き・大きさを、動かす PC から他の PC へ送る（Unity の NetworkTransform）。この Actor か親に、Network Object が要る。
  /// 受け取った PC では、少し前の位置を補間して滑らかに動かす。同じ Actor の Rigidbody は Kinematic になり、Character Controller は自分では動かなくなる
  /// </summary>
  TCLASS(DisplayName = "Network Transform", Category = "Network")
  class TAKO_API NetworkTransformComponent final : public Component {
    GENERATED_BODY()

  public: //定数
    static constexpr double kSendInterval       = 1.0 / 30.0;  ///< 位置と Replicated の値を送る間隔（秒）
    static constexpr double kInterpolationDelay = 0.1;         ///< 何秒前の位置を見せるか。届く間隔のむらを、この長さまで吸収する

  public: //構造体
    enum class Change : uint8_t {
      None,
      Moving,   ///< 動いている。落ちても、次が来る
      Settled,  ///< 止まったか、瞬間移動した。落ちると直らないので、必ず届ける
    };

  public: //メンバー関数
    /// <summary>
    /// 離れた所へ移す（リスポーンなど）。他の PC でも、間を補間せずに移る。動かす PC で呼ぶ
    /// </summary>
    void Teleport(const Vector3& worldPosition, const Vector3& worldRotation);

    //=====================================
    //NetworkManager が呼ぶ
    //=====================================
    /// <summary>
    /// 自分が動かす側かどうかに合わせて、Rigidbody と Character Controller を切り替える
    /// </summary>
    void UpdateAuthority();

    /// <summary>
    /// 前に送った値から変わっていれば、今の値を書く
    /// </summary>
    Change WriteChange(ByteWriter& out);

    /// <summary>
    /// 途中から来た人のために、一番新しい値を書く
    /// </summary>
    void WriteLatest(ByteWriter& out);

    /// <summary>
    /// WriteLatest の値へ、すぐに移る
    /// </summary>
    void ReadLatest(ByteReader& in);

    /// <summary>
    /// 届いた値を、補間の列に足す
    /// </summary>
    /// <param name="time">送った PC の時計（秒）</param>
    /// <param name="now">この PC の時計（秒）</param>
    void ReadChange(ByteReader& in, double time, double now);

    /// <summary>
    /// 届いた値の間を補間して、Actor を動かす
    /// </summary>
    void Interpolate(double now);

    //=====================================
    //Getter
    //=====================================
    NetworkAuthority GetAuthority() const { return authority_; }

    /// <summary>
    /// この PC が動かすなら true（オフラインでは、いつも true）
    /// </summary>
    bool HasAuthority() const;

  private: //構造体
    struct Snapshot {
      double     time = 0.0;
      Vector3    position{};
      Quaternion rotation{ 0.0f, 0.0f, 0.0f, 1.0f };
      Vector3    scale{ 1.0f, 1.0f, 1.0f };
    };

  private: //非公開関数
    Snapshot ReadActor() const;

    void ApplyToActor(const Snapshot& snapshot);

    void Write(ByteWriter& out, const Snapshot& snapshot, bool isTeleporting) const;

    /// <returns>読めなければ nullopt</returns>
    static std::optional<Snapshot> Read(ByteReader& in, bool* isTeleporting = nullptr);

    bool HasChanged(const Snapshot& snapshot, const Snapshot& previous) const;

  private: //メンバー変数
    TPROPERTY(Edit, Tooltip = "位置を決める PC。Server なら、クライアントが自分の PC だけで動かしても戻される")
    NetworkAuthority authority_ = NetworkAuthority::Server;
    TPROPERTY(Edit)
    bool syncPosition_ = true;
    TPROPERTY(Edit)
    bool syncRotation_ = true;
    TPROPERTY(Edit)
    bool syncScale_ = true;
    TPROPERTY(Edit, Tooltip = "親からの相対の値を送る。オフなら、ワールドでの値")
    bool inLocalSpace_ = false;
    TPROPERTY(Edit, Tooltip = "届いた位置の間を滑らかにつなぐ（その分、少し遅れて見える）。オフなら、届いた位置へすぐ移る")
    bool interpolate_ = true;

    //送る側
    std::optional<Snapshot> lastSent_;
    bool                    isMoving_      = false;  ///< 最後に送った後も動いていた（止まったことを、まだ知らせていない）
    bool                    isTeleporting_ = false;

    //受け取る側
    std::deque<Snapshot>    snapshots_;                ///< 古い順。先頭は、今見せている所の直前
    std::optional<double>   clockOffset_;              ///< この PC の時計 − 送った PC の時計（届くまでの時間も入る）
    bool                    isSettled_     = true;     ///< 最後の値まで動かし終えた

    std::optional<RigidbodyComponent::BodyType> originalBodyType_;  ///< Kinematic に変える前の種類
  };

} // namespace Tako
