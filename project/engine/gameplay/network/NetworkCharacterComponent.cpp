#include "NetworkCharacterComponent.h"
#include "Actor.h"
#include "CharacterControllerComponent.h"
#include "NetworkManager.h"
#include "NetworkObjectComponent.h"
#include "NetworkTransformComponent.h"
#include "ScriptComponent.h"

#include <algorithm>

namespace Tako {

  namespace {

    constexpr size_t   kMaxHistory      = 120;    // 2 秒分。これより長く返事が来なければ、古い分は比べられなくてよい
    constexpr size_t   kMaxResentSteps  = 12;     // 入力は落ちることがあるので、返事の来ていない分を毎回重ねて送る
    constexpr size_t   kMaxInputBytes   = 900;    // 重ねた入力の合計。1 回で送れる量に収める
    constexpr size_t   kMaxQueuedInputs = 30;
    constexpr uint32_t kMaxStepsPerTick = 2;      // 届くのが遅れて溜まった分は、2 倍の速さで追い付く
    constexpr uint32_t kMaxCredits      = 30;     // 入力を多く送って速く動くずるを防ぐ。途切れた後に追い付けるのは、この分まで
    constexpr float    kTolerance       = 0.01f;  // サーバーの位置とのずれが、これより小さければ直さない（m）

  } // namespace

  void NetworkCharacterComponent::FixedTick(float fixedDeltaTime)
  {
    if (!move_) {
      return;
    }
    if (IsSteppedByInput()) {
      credits_ = (std::min)(credits_ + 1, kMaxCredits);
      for (uint32_t i = 0; i < kMaxStepsPerTick && credits_ > 0 && !receivedInputs_.empty(); ++i) {
        const ReceivedInput input = std::move(receivedInputs_.front());
        receivedInputs_.pop_front();
        processedTick_ = input.tick;
        --credits_;
        Step(input.bytes);
      }
      return;
    }

    const auto* object = GetOwner()->GetComponent<NetworkObjectComponent>();
    if (object && !object->IsOwner()) {
      return;
    }
    ByteWriter input;
    readInput_(input);
    if (!IsPredicted()) {
      // この後の物理のステップが動かす
      ByteReader in(input.GetBytes());
      move_(in, fixedDeltaTime);
      return;
    }
    Step(input.GetBytes());
    const std::span<const uint8_t> bytes = input.GetBytes();
    history_.push_back({ ++tick_, { bytes.begin(), bytes.end() }, PhysicsWorld::GetInstance()->GetCharacterState(FindCharacter()), SaveState() });
    if (history_.size() > kMaxHistory) {
      history_.pop_front();
    }
  }

  void NetworkCharacterComponent::OnSiblingRemoved(Component* removed)
  {
    if (removed->IsA<ScriptComponent>()) {
      readInput_  = nullptr;
      move_       = nullptr;
      writeState_ = nullptr;
      readState_  = nullptr;
    }
  }

  bool NetworkCharacterComponent::WriteInputs(ByteWriter& out)
  {
    if (history_.empty() || history_.back().tick == sentTick_) {
      return false;
    }
    sentTick_ = history_.back().tick;

    size_t count     = 0;
    size_t byteCount = 0;
    while (count < history_.size() && count < kMaxResentSteps) {
      byteCount += history_[history_.size() - 1 - count].input.size() + 1;
      if (count > 0 && byteCount > kMaxInputBytes) {
        break;
      }
      ++count;
    }
    const size_t first = history_.size() - count;
    out.Write(history_[first].tick);
    out.Write(static_cast<uint8_t>(count));
    for (size_t i = first; i < history_.size(); ++i) {
      out.WriteVarUint(history_[i].input.size());
      out.WriteBytes(history_[i].input);
    }
    return true;
  }

  void NetworkCharacterComponent::ReadInputs(ByteReader& in)
  {
    const uint32_t firstTick = in.Read<uint32_t>();
    const uint32_t count     = in.Read<uint8_t>();
    for (uint32_t i = 0; i < count; ++i) {
      const std::span<const uint8_t> bytes = in.ReadBytes(static_cast<size_t>(in.ReadVarUint()));
      if (!in.IsValid()) {
        return;
      }
      // 重ねて送られた分
      if (firstTick + i <= receivedTick_) {
        continue;
      }
      receivedTick_ = firstTick + i;
      receivedInputs_.push_back({ receivedTick_, { bytes.begin(), bytes.end() } });
      if (receivedInputs_.size() > kMaxQueuedInputs) {
        receivedInputs_.pop_front();
      }
    }
  }

  bool NetworkCharacterComponent::WriteResult(ByteWriter& out)
  {
    if (!IsSteppedByInput() || processedTick_ == reportedTick_) {
      return false;
    }
    reportedTick_ = processedTick_;
    const PhysicsWorld::CharacterState character = PhysicsWorld::GetInstance()->GetCharacterState(FindCharacter());
    const std::vector<uint8_t>         state     = SaveState();
    out.Write(processedTick_);
    out.WriteVector(character.position);
    out.WriteVector(character.velocity);
    out.WriteVector(character.groundVelocity);
    out.WriteVarUint(state.size());
    out.WriteBytes(state);
    return true;
  }

  void NetworkCharacterComponent::ReadResult(ByteReader& in)
  {
    const uint32_t               tick = in.Read<uint32_t>();
    PhysicsWorld::CharacterState character;
    character.position       = in.ReadVector();
    character.velocity       = in.ReadVector();
    character.groundVelocity = in.ReadVector();
    const std::span<const uint8_t> state = in.ReadBytes(static_cast<size_t>(in.ReadVarUint()));
    // 順番が入れ替わって届いた、古い結果は使わない
    if (!in.IsValid() || !IsPredicted() || history_.empty() || tick < history_.front().tick || tick > history_.back().tick) {
      return;
    }
    while (history_.front().tick < tick) {
      history_.pop_front();
    }
    const PredictedStep predicted = std::move(history_.front());
    history_.pop_front();
    if ((predicted.character.position - character.position).Length() <= kTolerance && std::ranges::equal(predicted.state, state)) {
      return;
    }

    ++correctionCount_;
    isReplaying_ = true;
    PhysicsWorld*                       physics = PhysicsWorld::GetInstance();
    const PhysicsWorld::CharacterHandle handle  = FindCharacter();
    physics->BeginCharacterReplay(handle, character);
    if (readState_) {
      ByteReader stateReader(state);
      readState_(stateReader);
    }
    for (PredictedStep& step : history_) {
      Step(step.input);
      step.character = physics->GetCharacterState(handle);
      step.state     = SaveState();
    }
    physics->EndCharacterReplay(handle);
    isReplaying_ = false;
  }

  void NetworkCharacterComponent::Reset()
  {
    history_.clear();
    receivedInputs_.clear();
    tick_ = sentTick_ = receivedTick_ = processedTick_ = reportedTick_ = credits_ = 0;
  }

  bool NetworkCharacterComponent::IsSteppedByInput() const
  {
    const auto* object = GetOwner()->GetComponent<NetworkObjectComponent>();
    return object && NetworkManager::GetInstance()->IsServer() && IsServerAuthoritative() && !object->IsOwner();
  }

  bool NetworkCharacterComponent::IsPredicted() const
  {
    const auto* object = GetOwner()->GetComponent<NetworkObjectComponent>();
    return object && !NetworkManager::GetInstance()->HasAuthority() && IsServerAuthoritative() && object->IsOwner();
  }

  void NetworkCharacterComponent::Step(std::span<const uint8_t> input)
  {
    ByteReader in(input);
    if (move_(in, PhysicsWorld::kFixedDeltaTime)) {
      PhysicsWorld::GetInstance()->StepCharacter(FindCharacter());
    }
  }

  std::vector<uint8_t> NetworkCharacterComponent::SaveState() const
  {
    ByteWriter out;
    if (writeState_) {
      writeState_(out);
    }
    return { out.GetBytes().begin(), out.GetBytes().end() };
  }

  PhysicsWorld::CharacterHandle NetworkCharacterComponent::FindCharacter() const
  {
    const auto* controller = GetOwner()->GetComponent<CharacterControllerComponent>();
    return controller ? controller->GetCharacter() : PhysicsWorld::kInvalidCharacter;
  }

  bool NetworkCharacterComponent::IsServerAuthoritative() const
  {
    const auto* transform = GetOwner()->GetComponent<NetworkTransformComponent>();
    return transform && transform->GetAuthority() == NetworkAuthority::Server;
  }

} // namespace Tako
