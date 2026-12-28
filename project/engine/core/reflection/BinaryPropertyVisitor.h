#pragma once
#include "ByteStream.h"
#include "PropertyVisitor.h"

#include <vector>

namespace Tako {

  // 通信用。JSON と違い、名前を書かずに Reflect が渡す順に並べるので、読む側も同じ版でなければならない（NetworkManager が接続のときに確かめる）。
  // TPROPERTY の指定子で選ぶのは一番外側のプロパティだけで、選んだ TSTRUCT や std::vector の中は全部書く

  /// <summary>
  /// TPROPERTY をバイト列に書く
  /// </summary>
  class TAKO_API BinaryWriteVisitor final : public PropertyVisitor {
  public: //構造体
    /// <summary>
    /// 書いたプロパティ 1 つ。始まりは 1 つ前の end
    /// </summary>
    struct Property {
      const char* key;
      size_t      end;  ///< 書き終わった所の、ByteWriter の先頭からのバイト数
    };

  public: //メンバー関数
    /// <param name="requiredFlags">この指定子（kProp〜）を持つプロパティだけを書く。0 なら全部</param>
    explicit BinaryWriteVisitor(ByteWriter& out, uint32_t requiredFlags = 0) : out_(out), requiredFlags_(requiredFlags) {}

    //=====================================
    //Getter
    //=====================================
    const std::vector<Property>& GetProperties() const { return properties_; }

  protected: //非公開関数
    bool BeginStruct(const char* key, const PropertyMeta& meta) override;
    void EndStruct() override;
    bool BeginArray(const char* key, const PropertyMeta& meta, size_t& count) override;
    void EndArray() override;
    bool BeginOptional(const char* key, const PropertyMeta& meta, bool& hasValue) override;
    void EndOptional() override;

    void Visit(const char* key, bool& value, const PropertyMeta& meta) override;
    void Visit(const char* key, int32_t& value, const PropertyMeta& meta) override;
    void Visit(const char* key, uint32_t& value, const PropertyMeta& meta) override;
    void Visit(const char* key, float& value, const PropertyMeta& meta) override;
    void Visit(const char* key, Vector2& value, const PropertyMeta& meta) override;
    void Visit(const char* key, Vector3& value, const PropertyMeta& meta) override;
    void Visit(const char* key, Vector4& value, const PropertyMeta& meta) override;
    void Visit(const char* key, std::string& value, const PropertyMeta& meta) override;
    void Visit(const char* key, Transform& value, const PropertyMeta& meta) override;
    void Visit(const char* key, ActorRef& value, const PropertyMeta& meta) override;
    void VisitEnum(const char* key, int64_t& value, const PropertyMeta& meta) override;

  private: //非公開関数
    /// <summary>
    /// 一番外側のプロパティなら、始まりを控える
    /// </summary>
    /// <returns>書かないプロパティなら false</returns>
    bool Open(const char* key, const PropertyMeta& meta);

    /// <summary>
    /// 一番外側のプロパティなら、終わりを控える
    /// </summary>
    void Close();

  private: //メンバー変数
    ByteWriter&           out_;
    uint32_t              requiredFlags_;
    uint32_t              depth_ = 0;        ///< 0 なら、一番外側
    const char*           key_   = nullptr;  ///< 書いている途中の、一番外側のプロパティ
    std::vector<Property> properties_;
  };

  /// <summary>
  /// BinaryWriteVisitor の書いたバイト列を TPROPERTY に読む。足りない・おかしい値があれば、ByteReader の IsValid が false になり、残りの値は変えない
  /// </summary>
  class TAKO_API BinaryReadVisitor final : public PropertyVisitor {
  public: //メンバー関数
    /// <param name="requiredFlags">書いたときと同じ値</param>
    /// <param name="mask">n 番目のビットが立っていれば、書いたプロパティのうちの n 番目が in に入っている</param>
    explicit BinaryReadVisitor(ByteReader& in, uint32_t requiredFlags = 0, uint64_t mask = ~0ull) : in_(in), requiredFlags_(requiredFlags), mask_(mask) {}

  protected: //非公開関数
    bool BeginStruct(const char* key, const PropertyMeta& meta) override;
    void EndStruct() override;
    bool BeginArray(const char* key, const PropertyMeta& meta, size_t& count) override;
    void EndArray() override;
    bool BeginOptional(const char* key, const PropertyMeta& meta, bool& hasValue) override;
    void EndOptional() override;

    void Visit(const char* key, bool& value, const PropertyMeta& meta) override;
    void Visit(const char* key, int32_t& value, const PropertyMeta& meta) override;
    void Visit(const char* key, uint32_t& value, const PropertyMeta& meta) override;
    void Visit(const char* key, float& value, const PropertyMeta& meta) override;
    void Visit(const char* key, Vector2& value, const PropertyMeta& meta) override;
    void Visit(const char* key, Vector3& value, const PropertyMeta& meta) override;
    void Visit(const char* key, Vector4& value, const PropertyMeta& meta) override;
    void Visit(const char* key, std::string& value, const PropertyMeta& meta) override;
    void Visit(const char* key, Transform& value, const PropertyMeta& meta) override;
    void Visit(const char* key, ActorRef& value, const PropertyMeta& meta) override;
    void VisitEnum(const char* key, int64_t& value, const PropertyMeta& meta) override;

  private: //非公開関数
    /// <returns>in に入っていないプロパティか、もう読めなければ false</returns>
    bool Open(const PropertyMeta& meta);

    /// <summary>
    /// float を count 個読む。全部読めたときだけ out を変える
    /// </summary>
    void ReadFloats(const PropertyMeta& meta, float* const* out, size_t count);

  private: //メンバー変数
    ByteReader& in_;
    uint32_t    requiredFlags_;
    uint64_t    mask_;
    uint32_t    depth_ = 0;  ///< 0 なら、一番外側
    uint32_t    index_ = 0;  ///< 次に来る、一番外側のプロパティの番号
  };

} // namespace Tako
