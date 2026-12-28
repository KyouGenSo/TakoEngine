#include "BinaryPropertyVisitor.h"

namespace Tako {

  namespace {

    constexpr size_t kMaxFloats = 9;  // Transform

  } // namespace

  //==================================================================
  //BinaryWriteVisitor
  //==================================================================

  bool BinaryWriteVisitor::Open(const char* key, const PropertyMeta& meta)
  {
    if (depth_ > 0) { return true; }
    if ((meta.flags & requiredFlags_) != requiredFlags_) { return false; }
    key_ = key;
    return true;
  }

  void BinaryWriteVisitor::Close()
  {
    if (depth_ == 0) { properties_.push_back({ key_, out_.GetSize() }); }
  }

  bool BinaryWriteVisitor::BeginStruct(const char* key, const PropertyMeta& meta)
  {
    if (!Open(key, meta)) { return false; }
    ++depth_;
    return true;
  }

  void BinaryWriteVisitor::EndStruct()
  {
    --depth_;
    Close();
  }

  bool BinaryWriteVisitor::BeginArray(const char* key, const PropertyMeta& meta, size_t& count)
  {
    if (!Open(key, meta)) { return false; }
    out_.WriteVarUint(count);
    ++depth_;
    return true;
  }

  void BinaryWriteVisitor::EndArray()
  {
    --depth_;
    Close();
  }

  bool BinaryWriteVisitor::BeginOptional(const char* key, const PropertyMeta& meta, bool& hasValue)
  {
    if (!Open(key, meta)) { return false; }
    out_.Write(hasValue);
    if (!hasValue) {
      Close();
      return false;
    }
    ++depth_;
    return true;
  }

  void BinaryWriteVisitor::EndOptional()
  {
    --depth_;
    Close();
  }

  void BinaryWriteVisitor::Visit(const char* key, bool& value, const PropertyMeta& meta)
  {
    if (!Open(key, meta)) { return; }
    out_.Write(value);
    Close();
  }

  void BinaryWriteVisitor::Visit(const char* key, int32_t& value, const PropertyMeta& meta)
  {
    if (!Open(key, meta)) { return; }
    out_.Write(value);
    Close();
  }

  void BinaryWriteVisitor::Visit(const char* key, uint32_t& value, const PropertyMeta& meta)
  {
    if (!Open(key, meta)) { return; }
    out_.Write(value);
    Close();
  }

  void BinaryWriteVisitor::Visit(const char* key, float& value, const PropertyMeta& meta)
  {
    if (!Open(key, meta)) { return; }
    out_.Write(value);
    Close();
  }

  void BinaryWriteVisitor::Visit(const char* key, Vector2& value, const PropertyMeta& meta)
  {
    if (!Open(key, meta)) { return; }
    for (float component : { value.x, value.y }) { out_.Write(component); }
    Close();
  }

  void BinaryWriteVisitor::Visit(const char* key, Vector3& value, const PropertyMeta& meta)
  {
    if (!Open(key, meta)) { return; }
    for (float component : { value.x, value.y, value.z }) { out_.Write(component); }
    Close();
  }

  void BinaryWriteVisitor::Visit(const char* key, Vector4& value, const PropertyMeta& meta)
  {
    if (!Open(key, meta)) { return; }
    for (float component : { value.x, value.y, value.z, value.w }) { out_.Write(component); }
    Close();
  }

  void BinaryWriteVisitor::Visit(const char* key, std::string& value, const PropertyMeta& meta)
  {
    if (!Open(key, meta)) { return; }
    out_.WriteString(value);
    Close();
  }

  void BinaryWriteVisitor::Visit(const char* key, Transform& value, const PropertyMeta& meta)
  {
    if (!Open(key, meta)) { return; }
    for (const Vector3& part : { value.scale, value.rotate, value.translate }) {
      for (float component : { part.x, part.y, part.z }) { out_.Write(component); }
    }
    Close();
  }

  void BinaryWriteVisitor::Visit(const char* key, ActorRef& value, const PropertyMeta& meta)
  {
    if (!Open(key, meta)) { return; }
    out_.WriteVarUint(value.id);
    Close();
  }

  void BinaryWriteVisitor::VisitEnum(const char* key, int64_t& value, const PropertyMeta& meta)
  {
    if (!Open(key, meta)) { return; }
    out_.Write(value);
    Close();
  }

  //==================================================================
  //BinaryReadVisitor
  //==================================================================

  bool BinaryReadVisitor::Open(const PropertyMeta& meta)
  {
    if (depth_ > 0) { return in_.IsValid(); }
    if ((meta.flags & requiredFlags_) != requiredFlags_) { return false; }
    const uint32_t index = index_++;
    return index < 64 && (mask_ >> index & 1) != 0 && in_.IsValid();
  }

  void BinaryReadVisitor::ReadFloats(const PropertyMeta& meta, float* const* out, size_t count)
  {
    if (!Open(meta)) { return; }
    float values[kMaxFloats];
    for (size_t i = 0; i < count; ++i) { values[i] = in_.Read<float>(); }
    if (!in_.IsValid()) { return; }
    for (size_t i = 0; i < count; ++i) { *out[i] = values[i]; }
  }

  bool BinaryReadVisitor::BeginStruct([[maybe_unused]] const char* key, const PropertyMeta& meta)
  {
    if (!Open(meta)) { return false; }
    ++depth_;
    return true;
  }

  void BinaryReadVisitor::EndStruct()
  {
    --depth_;
  }

  bool BinaryReadVisitor::BeginArray([[maybe_unused]] const char* key, const PropertyMeta& meta, size_t& count)
  {
    if (!Open(meta)) { return false; }
    const uint64_t read = in_.ReadVarUint();
    // どの型の要素も 1 バイトは使うので、残りより多い数は嘘。呼び出し側がこの数だけメモリーを取るので、先に弾く
    if (!in_.IsValid() || read > in_.GetRemaining()) {
      in_.Fail();
      return false;
    }
    count = static_cast<size_t>(read);
    ++depth_;
    return true;
  }

  void BinaryReadVisitor::EndArray()
  {
    --depth_;
  }

  bool BinaryReadVisitor::BeginOptional([[maybe_unused]] const char* key, const PropertyMeta& meta, bool& hasValue)
  {
    if (!Open(meta)) { return false; }
    const bool read = in_.Read<bool>();
    if (!in_.IsValid()) { return false; }
    hasValue = read;
    if (!read) { return false; }
    ++depth_;
    return true;
  }

  void BinaryReadVisitor::EndOptional()
  {
    --depth_;
  }

  void BinaryReadVisitor::Visit([[maybe_unused]] const char* key, bool& value, const PropertyMeta& meta)
  {
    if (!Open(meta)) { return; }
    const bool read = in_.Read<bool>();
    if (in_.IsValid()) { value = read; }
  }

  void BinaryReadVisitor::Visit([[maybe_unused]] const char* key, int32_t& value, const PropertyMeta& meta)
  {
    if (!Open(meta)) { return; }
    const int32_t read = in_.Read<int32_t>();
    if (in_.IsValid()) { value = read; }
  }

  void BinaryReadVisitor::Visit([[maybe_unused]] const char* key, uint32_t& value, const PropertyMeta& meta)
  {
    if (!Open(meta)) { return; }
    const uint32_t read = in_.Read<uint32_t>();
    if (in_.IsValid()) { value = read; }
  }

  void BinaryReadVisitor::Visit([[maybe_unused]] const char* key, float& value, const PropertyMeta& meta)
  {
    float* const out[] = { &value };
    ReadFloats(meta, out, std::size(out));
  }

  void BinaryReadVisitor::Visit([[maybe_unused]] const char* key, Vector2& value, const PropertyMeta& meta)
  {
    float* const out[] = { &value.x, &value.y };
    ReadFloats(meta, out, std::size(out));
  }

  void BinaryReadVisitor::Visit([[maybe_unused]] const char* key, Vector3& value, const PropertyMeta& meta)
  {
    float* const out[] = { &value.x, &value.y, &value.z };
    ReadFloats(meta, out, std::size(out));
  }

  void BinaryReadVisitor::Visit([[maybe_unused]] const char* key, Vector4& value, const PropertyMeta& meta)
  {
    float* const out[] = { &value.x, &value.y, &value.z, &value.w };
    ReadFloats(meta, out, std::size(out));
  }

  void BinaryReadVisitor::Visit([[maybe_unused]] const char* key, std::string& value, const PropertyMeta& meta)
  {
    if (!Open(meta)) { return; }
    std::string read = in_.ReadString();
    if (in_.IsValid()) { value = std::move(read); }
  }

  void BinaryReadVisitor::Visit([[maybe_unused]] const char* key, Transform& value, const PropertyMeta& meta)
  {
    float* const out[kMaxFloats] = {
      &value.scale.x, &value.scale.y, &value.scale.z,
      &value.rotate.x, &value.rotate.y, &value.rotate.z,
      &value.translate.x, &value.translate.y, &value.translate.z,
    };
    ReadFloats(meta, out, std::size(out));
  }

  void BinaryReadVisitor::Visit([[maybe_unused]] const char* key, ActorRef& value, const PropertyMeta& meta)
  {
    if (!Open(meta)) { return; }
    const uint64_t read = in_.ReadVarUint();
    if (in_.IsValid()) { value.id = read; }
  }

  void BinaryReadVisitor::VisitEnum([[maybe_unused]] const char* key, int64_t& value, const PropertyMeta& meta)
  {
    if (!Open(meta)) { return; }
    const int64_t read = in_.Read<int64_t>();
    // 列挙子に無い値は、受け取った側の switch や配列の添字を壊すので受け取らない（値を組み合わせる enum は EnumAsInt にする）
    if (meta.enumInfo && (meta.flags & kPropEnumAsInt) == 0 && !meta.enumInfo->FindName(read)) { in_.Fail(); }
    if (in_.IsValid()) { value = read; }
  }

} // namespace Tako
