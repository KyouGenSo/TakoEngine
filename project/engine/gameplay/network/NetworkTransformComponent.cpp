#include "NetworkTransformComponent.h"
#include "Actor.h"
#include "CharacterControllerComponent.h"
#include "Mat4x4Func.h"
#include "NetworkCharacterComponent.h"
#include "NetworkManager.h"
#include "NetworkObjectComponent.h"
#include "QuatFunc.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace Tako {

  namespace {

    // 書いた値の種類。先頭の 1 バイトに入る
    constexpr uint8_t kHasPosition   = 1u << 0;
    constexpr uint8_t kHasRotation   = 1u << 1;
    constexpr uint8_t kHasScale      = 1u << 2;  // 無ければ、大きさは 1
    constexpr uint8_t kIsTeleporting = 1u << 3;

    // これより小さい変化は送らない（Unity の NetworkTransform の既定と同じくらいの細かさ）
    constexpr float kPositionThreshold = 0.001f;
    constexpr float kRotationThreshold = 0.0001f;  // クォータニオンの成分の差。0.01 度くらい
    constexpr float kScaleThreshold    = 0.01f;

    constexpr float  kRotationScale    = 32767.0f;  // -1〜1 を int16_t に入れる
    constexpr double kMaxClockError    = 0.5;       // 時計の差がこれより大きく変わったら、送る PC が替わったとみなす（秒）
    constexpr double kClockSmoothing   = 0.1;
    constexpr double kRestInterval     = 0.25;      // これより長く届かなかったら、その間は止まっていたとみなす（秒）
    constexpr size_t kMaxSnapshots     = 64;

    constexpr Vector3 kUnitScale{ 1.0f, 1.0f, 1.0f };

    bool IsFar(const Vector3& a, const Vector3& b, float threshold)
    {
      return std::abs(a.x - b.x) > threshold || std::abs(a.y - b.y) > threshold || std::abs(a.z - b.z) > threshold;
    }

    float Dot(const Quaternion& a, const Quaternion& b)
    {
      return a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    }

  } // namespace

  void NetworkTransformComponent::Teleport(const Vector3& worldPosition, const Vector3& worldRotation)
  {
    Transform world = GetOwner()->GetWorldTransform();
    world.translate = worldPosition;
    world.rotate    = worldRotation;
    GetOwner()->SetWorldTransform(world);
    isTeleporting_ = true;
  }

  void NetworkTransformComponent::UpdateAuthority()
  {
    const Actor& actor        = *GetOwner();
    const auto*  character    = actor.GetComponent<NetworkCharacterComponent>();
    const bool   hasAuthority = HasAuthority();
    if (!hasAuthority) {
      // また動かす側になったとき、最初に今の値を送る
      lastSent_.reset();
    }
    if (hasAuthority || (character && character->IsPredicted())) {
      // 他の PC から届いていた動きの続きで、上書きしない
      snapshots_.clear();
      isSettled_ = true;
    }
    if (auto* rigidbody = actor.GetComponent<RigidbodyComponent>()) {
      if (!hasAuthority && !originalBodyType_) {
        originalBodyType_ = rigidbody->GetBodyType();
        rigidbody->SetBodyType(RigidbodyComponent::BodyType::Kinematic);
      } else if (hasAuthority && originalBodyType_) {
        rigidbody->SetBodyType(*std::exchange(originalBodyType_, std::nullopt));
      }
    }
    if (auto* controller = actor.GetComponent<CharacterControllerComponent>()) {
      controller->SetSimulated(hasAuthority && !(character && character->IsSteppedByInput()));
    }
  }

  NetworkTransformComponent::Change NetworkTransformComponent::WriteChange(ByteWriter& out)
  {
    const Snapshot current       = ReadActor();
    const bool     isTeleporting = std::exchange(isTeleporting_, false);
    const bool     hasChanged    = lastSent_ && HasChanged(current, *lastSent_);
    if (lastSent_ && !hasChanged && !isMoving_ && !isTeleporting) {
      return Change::None;
    }
    // 途中の 1 回が落ちても次が来るが、止まったときの値が落ちると、ずれたまま残る
    isMoving_ = hasChanged && !isTeleporting;
    lastSent_ = current;
    Write(out, current, isTeleporting);
    return isMoving_ ? Change::Moving : Change::Settled;
  }

  void NetworkTransformComponent::WriteLatest(ByteWriter& out)
  {
    Write(out, HasAuthority() || snapshots_.empty() ? ReadActor() : snapshots_.back(), true);
  }

  void NetworkTransformComponent::ReadLatest(ByteReader& in)
  {
    if (const std::optional<Snapshot> snapshot = Read(in)) {
      snapshots_.clear();
      isSettled_ = true;
      ApplyToActor(*snapshot);
    }
  }

  void NetworkTransformComponent::ReadChange(ByteReader& in, double time, double now)
  {
    bool                    isTeleporting = false;
    std::optional<Snapshot> snapshot      = Read(in, &isTeleporting);
    const auto*             character     = GetOwner()->GetComponent<NetworkCharacterComponent>();
    if (!snapshot || (character && character->IsPredicted())) {
      return;
    }
    snapshot->time = time;

    // 届くまでの時間にはむらがあるので、時計の差は少しずつ合わせる
    const double offset = now - time;
    if (!clockOffset_ || std::abs(offset - *clockOffset_) > kMaxClockError) {
      clockOffset_ = offset;
      snapshots_.clear();
    } else {
      *clockOffset_ += (offset - *clockOffset_) * kClockSmoothing;
    }
    if (!snapshots_.empty() && time <= snapshots_.back().time) {
      return;
    }
    if (isTeleporting) {
      snapshots_.clear();
    } else if (snapshots_.empty() || time - snapshots_.back().time > kRestInterval) {
      // 止まっていた間を補間すると、動き出しが、止まっていた時間の分だけ間延びする
      Snapshot rest = snapshots_.empty() ? ReadActor() : snapshots_.back();
      rest.time     = time - kSendInterval;
      snapshots_.push_back(rest);
    }
    snapshots_.push_back(*snapshot);
    if (snapshots_.size() > kMaxSnapshots) {
      snapshots_.pop_front();
    }
    isSettled_ = false;
  }

  void NetworkTransformComponent::Interpolate(double now)
  {
    if (isSettled_ || snapshots_.empty() || HasAuthority()) {
      return;
    }
    const double time = now - *clockOffset_ - kInterpolationDelay;
    while (snapshots_.size() > 1 && (!interpolate_ || snapshots_[1].time <= time)) {
      snapshots_.pop_front();
    }
    const Snapshot& from = snapshots_.front();
    if (snapshots_.size() == 1) {
      ApplyToActor(from);
      isSettled_ = true;
      return;
    }
    const Snapshot& to    = snapshots_[1];
    const float     alpha = static_cast<float>(std::clamp((time - from.time) / (to.time - from.time), 0.0, 1.0));
    Snapshot        between;
    between.position = from.position + (to.position - from.position) * alpha;
    between.rotation = Quat::Slerp(from.rotation, to.rotation, alpha);
    between.scale    = from.scale + (to.scale - from.scale) * alpha;
    ApplyToActor(between);
  }

  bool NetworkTransformComponent::HasAuthority() const
  {
    const NetworkManager* network = NetworkManager::GetInstance();
    if (network->IsOffline()) {
      return true;
    }
    const NetworkObjectComponent* object = NetworkObjectComponent::FindFor(*GetOwner());
    if (!object) {
      return true;
    }
    return authority_ == NetworkAuthority::Owner ? object->IsOwner() : network->HasAuthority();
  }

  NetworkTransformComponent::Snapshot NetworkTransformComponent::ReadActor() const
  {
    const Transform transform = inLocalSpace_ ? GetOwner()->GetTransform() : GetOwner()->GetWorldTransform();
    Snapshot        snapshot;
    snapshot.position = transform.translate;
    snapshot.rotation = Quat::Normalize(Quat::FromEuler(transform.rotate));
    snapshot.scale    = transform.scale;
    return snapshot;
  }

  void NetworkTransformComponent::ApplyToActor(const Snapshot& snapshot)
  {
    Transform transform = inLocalSpace_ ? GetOwner()->GetTransform() : GetOwner()->GetWorldTransform();
    if (syncPosition_) { transform.translate = snapshot.position; }
    if (syncRotation_) { transform.rotate = Mat4x4::ExtractEulerAngles(Quat::ToMatrix(snapshot.rotation)); }
    if (syncScale_) { transform.scale = snapshot.scale; }
    if (inLocalSpace_) {
      GetOwner()->SetTransform(transform);
    } else {
      GetOwner()->SetWorldTransform(transform);
    }
  }

  void NetworkTransformComponent::Write(ByteWriter& out, const Snapshot& snapshot, bool isTeleporting) const
  {
    const bool hasScale = syncScale_ && IsFar(snapshot.scale, kUnitScale, 0.0f);
    out.Write(static_cast<uint8_t>((syncPosition_ ? kHasPosition : 0) | (syncRotation_ ? kHasRotation : 0) | (hasScale ? kHasScale : 0) | (isTeleporting ? kIsTeleporting : 0)));
    if (syncPosition_) {
      out.WriteVector(snapshot.position);
    }
    if (syncRotation_) {
      for (float value : { snapshot.rotation.x, snapshot.rotation.y, snapshot.rotation.z, snapshot.rotation.w }) {
        out.Write(static_cast<int16_t>(std::lround(std::clamp(value, -1.0f, 1.0f) * kRotationScale)));
      }
    }
    if (hasScale) {
      out.WriteVector(snapshot.scale);
    }
  }

  std::optional<NetworkTransformComponent::Snapshot> NetworkTransformComponent::Read(ByteReader& in, bool* isTeleporting)
  {
    const uint8_t flags = in.Read<uint8_t>();
    Snapshot      snapshot;
    if (flags & kHasPosition) {
      snapshot.position = in.ReadVector();
    }
    if (flags & kHasRotation) {
      for (float* value : { &snapshot.rotation.x, &snapshot.rotation.y, &snapshot.rotation.z, &snapshot.rotation.w }) {
        *value = static_cast<float>(in.Read<int16_t>()) / kRotationScale;
      }
      if (Dot(snapshot.rotation, snapshot.rotation) < 0.5f) {
        in.Fail();
      } else {
        snapshot.rotation = Quat::Normalize(snapshot.rotation);
      }
    }
    if (flags & kHasScale) {
      snapshot.scale = in.ReadVector();
    }
    if (isTeleporting) {
      *isTeleporting = (flags & kIsTeleporting) != 0;
    }
    return in.IsValid() ? std::optional(snapshot) : std::nullopt;
  }

  bool NetworkTransformComponent::HasChanged(const Snapshot& snapshot, const Snapshot& previous) const
  {
    if (syncPosition_ && IsFar(snapshot.position, previous.position, kPositionThreshold)) {
      return true;
    }
    if (syncRotation_) {
      // q と -q は同じ向き
      const float sign = Dot(snapshot.rotation, previous.rotation) < 0.0f ? -1.0f : 1.0f;
      if (std::abs(snapshot.rotation.x - previous.rotation.x * sign) > kRotationThreshold || std::abs(snapshot.rotation.y - previous.rotation.y * sign) > kRotationThreshold
          || std::abs(snapshot.rotation.z - previous.rotation.z * sign) > kRotationThreshold || std::abs(snapshot.rotation.w - previous.rotation.w * sign) > kRotationThreshold) {
        return true;
      }
    }
    return syncScale_ && IsFar(snapshot.scale, previous.scale, kScaleThreshold);
  }

} // namespace Tako
