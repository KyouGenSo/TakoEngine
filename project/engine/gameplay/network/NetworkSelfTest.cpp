#include "NetworkSelfTest.h"

#ifdef _DEBUG

#include "BinaryPropertyVisitor.h"
#include "ByteStream.h"
#include "MessageStream.h"
#include "ReflectionSelfTest.h"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace Tako {

  namespace {

    using TestObject = ReflectionSelfTestObject;

    std::vector<uint8_t> WriteAll(TestObject& object)
    {
      ByteWriter         out;
      BinaryWriteVisitor visitor(out);
      object.Reflect(visitor);
      return { out.GetBytes().begin(), out.GetBytes().end() };
    }

    bool ReadAll(TestObject& object, std::span<const uint8_t> bytes)
    {
      ByteReader        in(bytes);
      BinaryReadVisitor visitor(in);
      object.Reflect(visitor);
      return in.IsValid();
    }

    TestObject MakeSample()
    {
      TestObject object;
      object.value_      = 4.5f;
      object.count_      = -7;
      object.isEnabled_  = false;
      object.position_   = { -1.0f, 0.5f, 1000.0f };
      object.label_      = "通信";
      object.mode_       = TestObject::Mode::Third;
      object.target_.id  = 0xffffffffull;
      object.modes_      = { TestObject::Mode::First, TestObject::Mode::Third };
      object.weights_    = {};
      object.entries_.resize(2);
      object.entries_[1].values = { 1, -2, 3 };
      object.optionalValue_.reset();
      object.optionalMode_ = TestObject::Mode::Second;
      return object;
    }

    void CheckByteStream()
    {
      constexpr uint64_t kValues[] = { 0, 1, 127, 128, 16383, 16384, 0xffffffffull, (std::numeric_limits<uint64_t>::max)() };
      ByteWriter         out;
      for (uint64_t value : kValues) {
        out.WriteVarUint(value);
      }
      out.WriteString("abc");
      ByteReader in(out.GetBytes());
      for (uint64_t value : kValues) {
        [[maybe_unused]] const uint64_t read = in.ReadVarUint();
        assert(read == value);
      }
      [[maybe_unused]] const std::string text = in.ReadString();
      assert(text == "abc" && in.IsValid() && in.GetRemaining() == 0);

      // 足りなければ失敗し、その後は 0 しか返さない
      [[maybe_unused]] const uint8_t missing = in.Read<uint8_t>();
      assert(missing == 0 && !in.IsValid() && in.ReadVarUint() == 0 && in.ReadString().empty());

      // 終わりの無い数、残りより長い文字列、NaN
      const std::vector<uint8_t> endless(20, 0xff);
      ByteReader                 endlessReader(endless);
      endlessReader.ReadVarUint();
      assert(!endlessReader.IsValid());
      ByteWriter longString;
      longString.WriteVarUint((std::numeric_limits<uint64_t>::max)());
      ByteReader longStringReader(longString.GetBytes());
      assert(longStringReader.ReadString().empty() && !longStringReader.IsValid());
      ByteWriter notANumber;
      notANumber.Write(std::numeric_limits<float>::quiet_NaN());
      ByteReader notANumberReader(notANumber.GetBytes());
      assert(notANumberReader.Read<float>() == 0.0f && !notANumberReader.IsValid());

      // 普通の座標は通し、けた違いの座標は弾く
      ByteWriter vectors;
      vectors.WriteVector({ 1.0f, -2.0f, 3.0f });
      vectors.WriteVector({ 0.0f, 1.0e20f, 0.0f });
      ByteReader                     vectorReader(vectors.GetBytes());
      [[maybe_unused]] const Vector3 position = vectorReader.ReadVector();
      assert(position.x == 1.0f && position.y == -2.0f && position.z == 3.0f && vectorReader.IsValid());
      assert(vectorReader.ReadVector().y == 0.0f && !vectorReader.IsValid());
    }

    void CheckProperties()
    {
      TestObject                 sample = MakeSample();
      const std::vector<uint8_t> bytes  = WriteAll(sample);
      TestObject                 copy;
      [[maybe_unused]] const bool isRead = ReadAll(copy, bytes);
      assert(isRead && WriteAll(copy) == bytes);
      assert(copy.label_ == sample.label_ && copy.target_.id == sample.target_.id && copy.entries_.size() == 2 && copy.entries_[1].values == sample.entries_[1].values);
      assert(!copy.optionalValue_ && copy.optionalMode_ == TestObject::Mode::Second);

      // どこで切れていても、失敗と分かる
      for (size_t size = 0; size < bytes.size(); ++size) {
        TestObject                  cut;
        [[maybe_unused]] const bool isCutRead = ReadAll(cut, std::span(bytes).first(size));
        assert(!isCutRead);
      }

      // どのバイトが壊れていても、範囲の外を読んだり、大きいメモリーを取ったりしない（値は、読めた物になる）
      for (size_t i = 0; i < bytes.size(); ++i) {
        for (uint8_t value : { uint8_t{ 0x00 }, uint8_t{ 0x7f }, uint8_t{ 0xff } }) {
          std::vector<uint8_t> broken = bytes;
          broken[i]                   = value;
          TestObject object;
          ReadAll(object, broken);
          assert(object.entries_.size() <= bytes.size() && object.weights_.size() <= bytes.size());
        }
      }

      // 列挙子に無い値
      TestObject unknown = MakeSample();
      unknown.mode_      = static_cast<TestObject::Mode>(99);
      TestObject                  target;
      [[maybe_unused]] const bool isUnknownRead = ReadAll(target, WriteAll(unknown));
      assert(!isUnknownRead && target.mode_ == TestObject::Mode::Second);
    }

    /// <summary>
    /// 変わったプロパティだけを送る（NetworkObjectComponent::WriteValues と同じやり方）
    /// </summary>
    void CheckChangedProperties()
    {
      TestObject         sample = MakeSample();
      ByteWriter         out;
      BinaryWriteVisitor writer(out);
      sample.Reflect(writer);
      const auto&  properties = writer.GetProperties();
      const auto   label      = std::ranges::find_if(properties, [](const auto& property) { return std::string_view(property.key).starts_with("label"); });
      assert(label != properties.end() && label != properties.begin());
      const size_t index = static_cast<size_t>(label - properties.begin());
      const size_t begin = properties[index - 1].end;

      TestObject        target;
      ByteReader        in(out.GetBytes().subspan(begin, label->end - begin));
      BinaryReadVisitor reader(in, 0, 1ull << index);
      target.Reflect(reader);
      assert(in.IsValid() && in.GetRemaining() == 0);
      assert(target.label_ == sample.label_ && target.count_ == TestObject{}.count_ && target.mode_ == TestObject{}.mode_);
    }

    void CheckMessageStream()
    {
      const std::vector<uint8_t> shortMessage(10, 1);
      const std::vector<uint8_t> emptyMessage;
      std::vector<uint8_t>       longMessage(5000);
      for (size_t i = 0; i < longMessage.size(); ++i) {
        longMessage[i] = static_cast<uint8_t>(i);
      }

      MessageStream sender;
      MessageStream receiver;
      for (const std::vector<uint8_t>* message : { &shortMessage, &emptyMessage, &std::as_const(longMessage), &shortMessage }) {
        [[maybe_unused]] const bool isAdded = sender.Add(*message);
        assert(isAdded);
      }
      std::vector<std::vector<uint8_t>> received;
      sender.Flush([&](std::span<const uint8_t> packet) {
        assert(packet.size() <= NetworkTransport::kMaxPacketSize);
        receiver.Receive(packet);
        while (std::optional<std::vector<uint8_t>> message = receiver.TakeNext()) {
          received.push_back(std::move(*message));
        }
      });
      assert((received == std::vector{ shortMessage, emptyMessage, longMessage, shortMessage }));

      [[maybe_unused]] const bool isTooLargeAdded = sender.Add(std::vector<uint8_t>(MessageStream::kMaxMessageSize + 1));
      assert(!isTooLargeAdded);
      receiver.Receive(std::vector<uint8_t>(8, 0xff));
      assert(!receiver.TakeNext() && receiver.IsBroken());
    }

  } // namespace

  void RunNetworkSelfTest()
  {
    CheckByteStream();
    CheckProperties();
    CheckChangedProperties();
    CheckMessageStream();
  }

} // namespace Tako

#endif // _DEBUG
