#include "NetworkObjectComponent.h"
#include "Actor.h"
#include "BaseScene.h"
#include "Hash.h"
#include "Logger.h"
#include "NetworkCharacterComponent.h"
#include "NetworkTransformComponent.h"
#include "Prefab.h"
#include "Script.h"
#include "ScriptComponent.h"
#include "TypeRegistry.h"

#include <algorithm>
#include <limits>

namespace Tako {

  namespace {

    constexpr uint32_t kUnknownIndex   = (std::numeric_limits<uint32_t>::max)();
    constexpr size_t   kMaxProperties  = 64;   // 変わった物を、uint64_t のビットで表す
    constexpr size_t   kMaxPendingRpcs = 256;

    uint32_t HashRpcName(std::string_view name)
    {
      Fnv1aHasher hasher;
      hasher.Add(name);
      return static_cast<uint32_t>(hasher.Get() ^ (hasher.Get() >> 32));
    }

    /// <summary>
    /// 他の PC の BaseScene::Spawn に渡す名前。シーンに置いただけの Actor なら空
    /// </summary>
    std::string GetSpawnName(const Actor& actor)
    {
      if (actor.IsPrefabRoot()) {
        return actor.GetPrefab();
      }
      return actor.GetPrefab().empty() && &actor.GetType() != &Actor::StaticType() ? actor.GetType().name : "";
    }

  } // namespace

  NetworkObjectComponent::~NetworkObjectComponent()
  {
    // 届いた物から作った Actor は、BeginPlay の前から登録されている
    NetworkManager::GetInstance()->Unregister(this);
  }

  void NetworkObjectComponent::BeginPlay()
  {
    NetworkManager::GetInstance()->Register(this);
  }

  void NetworkObjectComponent::Tick([[maybe_unused]] float deltaTime)
  {
    hasTicked_ = true;
    for (const auto& [actorIndex, componentIndex] : std::exchange(pendingNotifies_, {})) {
      if (Component* target = FindTarget(actorIndex, componentIndex)) {
        target->OnReplicated();
      }
    }
    for (const PendingRpc& rpc : std::exchange(pendingRpcs_, {})) {
      ReceiveRpc(rpc.message, rpc.sender, rpc.isToServer);
    }
  }

  void NetworkObjectComponent::EndPlay()
  {
    hasTicked_ = false;
    NetworkManager::GetInstance()->Unregister(this);
  }

  void NetworkObjectComponent::PrepareSync()
  {
    actorIds_.clear();
    values_.clear();
    const auto addActor = [this](const auto& self, const Actor& actor) -> void {
      actorIds_.push_back(actor.GetId());
      for (const Actor* child : actor.GetChildren()) {
        self(self, *child);
      }
    };
    addActor(addActor, *GetOwner());

    ForEachActor([this](uint32_t index, Actor& actor) {
      for (uint32_t i = 0; i < actor.GetComponents().size(); ++i) {
        Component* target = FindTarget(index, i);
        if (!target) {
          continue;
        }
        ByteWriter         bytes;
        BinaryWriteVisitor visitor(bytes, kPropReplicated);
        target->Reflect(visitor);
        if (visitor.GetProperties().size() > kMaxProperties) {
          Logger::Log("NetworkObject: %s has more than %zu Replicated properties. The rest is not sent\n", target->GetType().name, kMaxProperties);
        }
        if (!visitor.GetProperties().empty()) {
          values_.push_back({ index, i, {}, {} });
        }
      }
    });
  }

  void NetworkObjectComponent::WriteSpawn(ByteWriter& out)
  {
    const Actor&    root  = *GetOwner();
    const Transform world = root.GetWorldTransform();
    out.WriteVarUint(root.GetId());
    out.WriteString(GetSpawnName(root));
    out.Write(owner_);
    out.WriteVector(world.scale);
    out.WriteVector(world.rotate);
    out.WriteVector(world.translate);

    // 作る側では、プレハブの中の番号に、サーバーと同じ ID を割り当てる
    out.WriteVarUint(actorIds_.size());
    for (uint32_t i = 0; i < actorIds_.size(); ++i) {
      const Actor* actor      = FindActor(i);
      const bool   isInPrefab = actor && actor->GetPrefab() == root.GetPrefab() && actor->GetPrefabRoot() == root.GetId();
      out.WriteVarUint(actorIds_[i]);
      out.WriteVarUint(isInPrefab ? actor->GetPrefabNode() : 0);
    }

    WriteValues(out, true);

    ForEachActor([&out](uint32_t index, Actor& actor) {
      auto* transform = actor.GetComponent<NetworkTransformComponent>();
      if (!transform || index == kUnknownIndex) {
        return;
      }
      ByteWriter value;
      transform->WriteLatest(value);
      out.WriteVarUint(index + 1ull);
      out.WriteVarUint(value.GetSize());
      out.WriteBytes(value.GetBytes());
    });
    out.WriteVarUint(0);
  }

  NetworkObjectComponent* NetworkObjectComponent::ReadSpawn(ByteReader& in, BaseScene& scene)
  {
    const ActorId     rootId = in.ReadVarUint();
    const std::string name   = in.ReadString();
    const ClientId    owner  = in.Read<ClientId>();
    Transform         world{};
    world.scale     = in.ReadVector();
    world.rotate    = in.ReadVector();
    world.translate = in.ReadVector();

    std::vector<ActorId> actorIds;
    ActorIdMap           nodes;
    const uint64_t       count = in.ReadVarUint();
    for (uint64_t i = 0; i < count && in.IsValid(); ++i) {
      const ActorId id   = in.ReadVarUint();
      const ActorId node = in.ReadVarUint();
      actorIds.push_back(id);
      // 根のほかの 0 は、プレハブの物ではない（後から子にした物）
      if (node != 0 || i == 0) {
        nodes[node] = id;
      }
    }
    if (!in.IsValid() || actorIds.empty()) {
      Logger::Log("NetworkObject: received a broken spawn message\n");
      return nullptr;
    }

    Actor* root = scene.FindActor(rootId);
    if (!root && !name.empty()) {
      root = scene.SpawnWithIds(name, nodes);
    }
    auto* object = root ? root->GetComponent<NetworkObjectComponent>() : nullptr;
    if (!object) {
      Logger::Log("NetworkObject: the actor %llu (\"%s\") of the server could not be created. Only prefabs, Actor types and actors placed in the scene can be synchronized\n",
        static_cast<unsigned long long>(rootId), name.c_str());
      return nullptr;
    }
    object->actorIds_  = std::move(actorIds);
    object->isSpawned_ = true;
    object->ApplyOwner(owner);
    root->SetWorldTransform(world);
    object->ReadValues(in);

    while (const uint64_t index = in.ReadVarUint()) {
      ByteReader value(in.ReadBytes(static_cast<size_t>(in.ReadVarUint())));
      Actor*     actor     = object->FindActor(static_cast<uint32_t>(index - 1));
      auto*      transform = actor ? actor->GetComponent<NetworkTransformComponent>() : nullptr;
      if (transform) {
        transform->ReadLatest(value);
      }
    }
    return object;
  }

  bool NetworkObjectComponent::WriteChanges(ByteWriter& out)
  {
    ByteWriter values;
    if (WriteValues(values, false) == 0) {
      return false;
    }
    out.WriteVarUint(GetOwner()->GetId());
    out.WriteBytes(values.GetBytes());
    return true;
  }

  uint32_t NetworkObjectComponent::WriteValues(ByteWriter& out, bool isFull)
  {
    uint32_t writtenCount = 0;
    for (ReplicatedValues& last : values_) {
      Component* target = FindTarget(last.actorIndex, last.componentIndex);
      if (!target) {
        continue;
      }
      ByteWriter         bytes;
      BinaryWriteVisitor visitor(bytes, kPropReplicated);
      target->Reflect(visitor);

      const std::vector<BinaryWriteVisitor::Property>& properties = visitor.GetProperties();
      const std::span<const uint8_t>                   current    = bytes.GetBytes();
      const std::span<const uint8_t>                   previous   = last.bytes;
      const bool                                       isFirst    = last.bytes.empty();
      ByteWriter changed;
      uint64_t   mask      = 0;
      size_t     begin     = 0;
      size_t     lastBegin = 0;
      for (size_t i = 0; i < properties.size() && i < kMaxProperties; ++i) {
        const std::span<const uint8_t> value     = current.subspan(begin, properties[i].end - begin);
        const std::span<const uint8_t> lastValue = i < last.ends.size() ? previous.subspan(lastBegin, last.ends[i] - lastBegin) : std::span<const uint8_t>{};
        if (isFull || isFirst || !std::ranges::equal(value, lastValue)) {
          mask |= 1ull << i;
          changed.WriteBytes(value);
        }
        begin     = properties[i].end;
        lastBegin = i < last.ends.size() ? last.ends[i] : lastBegin;
      }

      // 途中から来た人へ全部を送るときは、覚えている値を変えない（他の人には、まだ送っていない）
      if (!isFull || isFirst) {
        last.bytes.assign(current.begin(), current.end());
        last.ends.clear();
        for (const BinaryWriteVisitor::Property& property : properties) {
          last.ends.push_back(property.end);
        }
      }
      if (mask != 0) {
        out.WriteVarUint(last.actorIndex + 1ull);
        out.WriteVarUint(last.componentIndex);
        out.WriteVarUint(mask);
        out.WriteVarUint(changed.GetSize());
        out.WriteBytes(changed.GetBytes());
        ++writtenCount;
      }
    }
    out.WriteVarUint(0);
    return writtenCount;
  }

  void NetworkObjectComponent::ReadValues(ByteReader& in)
  {
    while (const uint64_t index = in.ReadVarUint()) {
      const uint32_t                 actorIndex     = static_cast<uint32_t>(index - 1);
      const uint32_t                 componentIndex = static_cast<uint32_t>(in.ReadVarUint());
      const uint64_t                 mask           = in.ReadVarUint();
      const std::span<const uint8_t> bytes          = in.ReadBytes(static_cast<size_t>(in.ReadVarUint()));
      Component*                     target         = in.IsValid() ? FindTarget(actorIndex, componentIndex) : nullptr;
      if (!target) {
        continue;
      }
      ByteReader        values(bytes);
      BinaryReadVisitor visitor(values, kPropReplicated, mask);
      target->Reflect(visitor);
      if (!values.IsValid()) {
        Logger::Log("NetworkObject: the received values of %s could not be read\n", target->GetType().name);
        continue;
      }
      if (hasTicked_) {
        target->OnReplicated();
      } else {
        pendingNotifies_.emplace_back(actorIndex, componentIndex);
      }
    }
  }

  void NetworkObjectComponent::ReceiveRpc(std::span<const uint8_t> message, ClientId sender, bool isToServer)
  {
    // 受け取る関数は、スクリプトの BeginPlay で登録される
    if (!hasTicked_) {
      if (pendingRpcs_.size() < kMaxPendingRpcs) {
        pendingRpcs_.push_back({ { message.begin(), message.end() }, sender, isToServer });
      }
      return;
    }
    ByteReader     in(message);
    const uint32_t id    = in.Read<uint32_t>();
    const auto     found = std::ranges::find(rpcs_, id, &Rpc::id);
    if (!in.IsValid() || found == rpcs_.end() || !HasComponent(found->listener)) {
      Logger::Log("NetworkObject: \"%s\" received an RPC that is not registered\n", GetOwner()->GetName().c_str());
      return;
    }
    if (isToServer && sender != owner_ && found->permission == RpcPermission::Owner) {
      Logger::Log("NetworkObject: the RPC \"%s\" from client %u was ignored because the client does not own \"%s\"\n", found->name.c_str(), sender, GetOwner()->GetName().c_str());
      return;
    }
    // 呼んだ関数が RegisterRpc しても壊れないよう、写してから呼ぶ
    const Rpc rpc = *found;
    if (!rpc.invoke(in, sender)) {
      Logger::Log("NetworkObject: the arguments of the RPC \"%s\" from client %u could not be read\n", rpc.name.c_str(), sender);
    }
  }

  void NetworkObjectComponent::ForEachActor(const std::function<void(uint32_t index, Actor& actor)>& function) const
  {
    const auto visit = [this, &function](const auto& self, Actor& actor) -> void {
      const auto found = std::ranges::find(actorIds_, actor.GetId());
      function(found != actorIds_.end() ? static_cast<uint32_t>(found - actorIds_.begin()) : kUnknownIndex, actor);
      for (Actor* child : actor.GetChildren()) {
        // 子に別の Network Object があれば、そこから下はそちらの分
        if (!child->GetComponent<NetworkObjectComponent>()) {
          self(self, *child);
        }
      }
    };
    visit(visit, *GetOwner());
  }

  void NetworkObjectComponent::SetOwnerClientId(ClientId owner)
  {
    if (!NetworkManager::GetInstance()->HasAuthority()) {
      Logger::Log("NetworkObject: only the server can change the owner of \"%s\"\n", GetOwner()->GetName().c_str());
      return;
    }
    if (owner_ != owner) {
      ApplyOwner(owner);
      hasOwnerChanged_ = true;
    }
  }

  void NetworkObjectComponent::ApplyOwner(ClientId owner)
  {
    if (owner_ == owner) {
      return;
    }
    owner_ = owner;
    if (auto* character = GetOwner()->GetComponent<NetworkCharacterComponent>()) {
      character->Reset();
    }
  }

  bool NetworkObjectComponent::IsOwner() const
  {
    return owner_ == NetworkManager::GetInstance()->GetLocalClientId();
  }

  Actor* NetworkObjectComponent::FindActor(uint32_t index) const
  {
    return index < actorIds_.size() && GetOwner()->GetScene() ? GetOwner()->GetScene()->FindActor(actorIds_[index]) : nullptr;
  }

  NetworkObjectComponent* NetworkObjectComponent::FindFor(const Actor& actor)
  {
    for (const Actor* current = &actor; current; current = current->GetParent()) {
      if (auto* object = current->GetComponent<NetworkObjectComponent>()) {
        return object;
      }
    }
    return nullptr;
  }

  void NetworkObjectComponent::AddRpc(const Component* listener, std::string_view name, RpcPermission permission, std::function<bool(ByteReader& in, ClientId sender)> invoke)
  {
    const uint32_t id = HashRpcName(name);
    if (const auto found = std::ranges::find(rpcs_, id, &Rpc::id); found != rpcs_.end()) {
      if (found->name != name || (found->listener != listener && HasComponent(found->listener))) {
        Logger::Log("NetworkObject: the RPC \"%.*s\" of \"%s\" is registered twice. The last one is used\n", static_cast<int>(name.size()), name.data(), GetOwner()->GetName().c_str());
      }
      rpcs_.erase(found);
    }
    rpcs_.push_back({ id, std::string(name), listener, permission, std::move(invoke) });
  }

  void NetworkObjectComponent::SendRpcBytes(RpcTarget target, std::string_view name, std::span<const uint8_t> arguments)
  {
    NetworkManager* network      = NetworkManager::GetInstance();
    const bool      hasAuthority = network->HasAuthority();
    if (target != RpcTarget::Server && !hasAuthority) {
      Logger::Log("NetworkObject: only the server can send the RPC \"%.*s\" to clients\n", static_cast<int>(name.size()), name.data());
      return;
    }

    ByteWriter call;
    call.Write(HashRpcName(name));
    call.WriteBytes(arguments);

    bool runsHere = hasAuthority;
    if (target == RpcTarget::Owner) {
      runsHere = IsOwner();
    } else if (target == RpcTarget::ClientsAndHost) {
      runsHere = network->GetMode() != NetworkManager::Mode::Server;
    }
    if (!network->IsOffline() && (target == RpcTarget::ClientsAndHost || !runsHere)) {
      ByteWriter message;
      message.WriteVarUint(GetOwner()->GetId());
      message.WriteBytes(call.GetBytes());
      network->QueueRpc(target == RpcTarget::Owner ? owner_ : kServerClientId, message.GetBytes());
    }
    if (runsHere) {
      ReceiveRpc(call.GetBytes(), network->GetLocalClientId(), target == RpcTarget::Server);
    }
  }

  Component* NetworkObjectComponent::FindTarget(uint32_t actorIndex, uint32_t componentIndex) const
  {
    const Actor* actor = FindActor(actorIndex);
    if (!actor || componentIndex >= actor->GetComponents().size() || FindFor(*actor) != this) {
      return nullptr;
    }
    Component* component = actor->GetComponents()[componentIndex].get();
    return component->IsA<ScriptComponent>() ? static_cast<ScriptComponent*>(component)->GetScript() : component;
  }

  bool NetworkObjectComponent::HasComponent(const Component* component) const
  {
    bool isFound = false;
    ForEachActor([component, &isFound](uint32_t, Actor& actor) {
      for (const std::unique_ptr<Component>& own : actor.GetComponents()) {
        isFound |= own.get() == component || (own->IsA<ScriptComponent>() && static_cast<const ScriptComponent&>(*own).GetScript() == component);
      }
    });
    return isFound;
  }

} // namespace Tako
