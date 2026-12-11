#pragma once
#include "GpuResource.h"
#include "Vector2.h"
#include <atomic>
#include <cstdint>
#include <d3d12.h>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include <wrl.h>

struct stbtt_fontinfo;

namespace Tako {

  /// <summary>
  /// フォント 1 つと、字の距離場（SDF）を並べたアトラス。
  /// フォントファイル（.ttf / .otf）は使った字だけを足していき、焼き込みフォント（kBakedExtension）は焼いた字を全部持つ
  /// </summary>
  class TAKO_API Font {
  public: //定数
    static constexpr const char* kDirectory       = "resources/Fonts/";
    static constexpr const char* kDefaultKey      = "EngineResources/Fonts/NotoSansJP-Regular.otf";  ///< キーが空、または読めないときに使う
    static constexpr const char* kBakedExtension  = ".sdffont";                                      ///< 焼き込みフォント。アトラスと字の表だけを持ち、元のフォントファイルが要らない
    static constexpr float       kBakeSize        = 48.0f;                                           ///< アトラスに焼く字の大きさ（em の px）
    static constexpr int         kSpread          = 6;                                               ///< 輪郭の外と内に持つ距離（アトラスの px）。縁取りの太さの上限になる
    static constexpr int         kAtlasSize       = 2048;                                            ///< フォントファイルのアトラスの 1 辺（全角で約 1100 字）
    static constexpr int         kBakedAtlasWidth = 4096;                                            ///< 焼き込みフォントのアトラスの幅。高さは焼いた字の数で決まる

  private: //定数
    static constexpr int kMaxNewGlyphsPerFrame = 16;  ///< 1 フレームに距離場を作る字数（全フォントの合計）。残りは次のフレームに回す。1 字は Release で平均 0.14ms、Debug で 1.1ms（130 字で計測）

  public: //構造体
    /// <summary>
    /// 字 1 つの、アトラス上の位置と字組みの値。長さは em を 1 とした値
    /// </summary>
    struct Glyph {
      int     index   = 0;     ///< フォント内のグリフ番号（カーニングを引くのに使う）
      Vector2 uvMin   = {};
      Vector2 uvMax   = {};
      Vector2 offset  = {};    ///< ベースライン上のペン位置から四角の左上まで（下が正）
      Vector2 size    = {};    ///< 四角の大きさ。空白など形の無い字は 0
      float   advance = 0.0f;
    };

#ifdef TAKO_EDITOR
    /// <summary>
    /// Bake の進み具合。別スレッドの Bake が書き、UI のスレッドが読む
    /// </summary>
    struct BakeProgress {
      std::atomic<const char*> step       = "";     ///< 今の作業の名前（文字列リテラル）
      std::atomic<int>         done       = 0;
      std::atomic<int>         total      = 0;
      std::atomic<bool>        isCanceled = false;  ///< true にすると、Bake は何も書かずに false を返す
    };
#endif

  public: //メンバー関数
    ~Font();
    Font(const Font&) = delete;
    Font& operator=(const Font&) = delete;

    /// <summary>
    /// キーのフォント。初めてのキーはここで読み、読めなければ既定のフォントを返す
    /// </summary>
    /// <param name="key">kDirectory からのパス（EngineResources/ 始まりはそのまま）。空なら既定のフォント</param>
    /// <returns>既定のフォントも読めなければ nullptr</returns>
    static Font* Get(const std::string& key);

    /// <summary>
    /// 1 フレームに作る字数の上限を戻す
    /// </summary>
    static void BeginFrame();

    /// <summary>
    /// 読み込んだフォントを全部解放する
    /// </summary>
    static void Finalize();

    /// <summary>
    /// 字を引く。初めての字は距離場を作ってアトラスへ足す
    /// </summary>
    /// <returns>このフレームの上限を超えていて作れなかったら nullptr（次のフレームに引き直す）</returns>
    const Glyph* FindGlyph(char32_t codepoint);

    /// <summary>
    /// アトラスに足した字を GPU へ送る（足していなければ何もしない）。この字を描く前に呼ぶ
    /// </summary>
    void Upload();

#ifdef TAKO_EDITOR
    /// <summary>
    /// フォントファイルを焼き込みフォントにして書き出す。GPU にもフォントのキャッシュにも触れないので、別スレッドから呼べる
    /// </summary>
    /// <param name="sourcePath">元の .ttf / .otf</param>
    /// <param name="characters">焼く字。フォントに無い字は飛ばす。空白（U+0020・U+3000）とタブは、ここに無くても焼く</param>
    /// <param name="allGlyphs">characters に加えて、フォントにある字を全部焼く</param>
    /// <param name="outputPath">書き出す先（拡張子は kBakedExtension）。書き終えてから置き換える</param>
    /// <param name="message">成功なら焼いた字数などの結果、失敗なら理由</param>
    /// <param name="progress">進み具合の書き先。要らなければ nullptr</param>
    /// <returns>書き出せたら true</returns>
    static bool Bake(const std::filesystem::path& sourcePath, std::u32string_view characters, bool allGlyphs, const std::filesystem::path& outputPath,
                     std::string& message, BakeProgress* progress = nullptr);

    /// <summary>
    /// キーのフォントを、このエディタの起動中に読もうとしたか（読めなかった場合も含む）。
    /// 読んだ後にファイルを焼き直しても、エディタを起動し直すまで表示は変わらない
    /// </summary>
    static bool IsCached(const std::string& key);
#endif

    //===========================================================
    //Getter
    //===========================================================
    /// <summary>
    /// left の次に right を置くときに、送りへ足す値（em を 1 とした値）
    /// </summary>
    float GetKerning(const Glyph& left, const Glyph& right) const;

    /// <summary>
    /// SDF の値 0〜1 が表す距離（アトラスの px）。全フォントで同じ
    /// </summary>
    static float GetPixelRange();

    /// <summary>
    /// SDF の値 0〜1 が表す距離（このフォントのアトラスの UV）
    /// </summary>
    Vector2 GetUnitRange() const;

    uint32_t GetSrvIndex() const { return srvIndex_; }
    float GetAscent() const { return ascent_; }
    float GetDescent() const { return descent_; }
    float GetLineGap() const { return lineGap_; }

  private: //構造体
    /// <summary>
    /// 焼き込みフォントのカーニング 1 組。pair の昇順に並べて持つ
    /// </summary>
    struct Kerning {
      uint32_t pair  = 0;     ///< 左のグリフ番号 << 16 | 右のグリフ番号
      float    value = 0.0f;  ///< 送りへ足す値（em を 1 とした値）
    };

  private: //非公開関数
    Font();

    /// <summary>
    /// ファイルを読み、アトラスのテクスチャを作る
    /// </summary>
    /// <returns>読めなければ false</returns>
    bool Load(const std::string& key);

    /// <summary>
    /// 焼き込みフォントを読む。大きさや版が合わないファイルは読まない
    /// </summary>
    bool LoadBaked(const std::filesystem::path& path);

    /// <summary>
    /// アトラスのテクスチャと、その写し（pixels_、0 で埋める）と SRV を作る
    /// </summary>
    bool CreateAtlas(int width, int height);

  private: //メンバー変数
    //フォント
    std::vector<unsigned char>      fileData_;         ///< info_ が指し続けるので、フォントと同じ間持つ
    std::unique_ptr<stbtt_fontinfo> info_;             ///< 焼き込みフォントでは null（字を足せない）
    float                           emScale_  = 0.0f;  ///< フォントの単位 → em を 1 とした値
    float                           ascent_   = 0.0f;  ///< ベースラインから上（em を 1 とした値、正）
    float                           descent_  = 0.0f;  ///< ベースラインから下（em を 1 とした値、負）
    float                           lineGap_  = 0.0f;

    //字
    std::unordered_map<char32_t, Glyph> glyphs_;    ///< 焼き込みフォントでは、キー 0 が無い字の代わり（.notdef）
    std::vector<Kerning>                kernings_;  ///< 焼き込みフォントだけが持つ（フォントファイルは info_ から引く）

    //アトラス
    GpuResource                            atlas_;
    Microsoft::WRL::ComPtr<ID3D12Resource> uploadBuffer_;              ///< アトラス全面の写し。字はここへ書いてからまとめて送る。焼き込みフォントは送ったら解放する
    unsigned char*                         pixels_         = nullptr;  ///< uploadBuffer_ の常駐マップ先
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT     footprint_      = {};
    uint32_t                               srvIndex_       = 0;
    int                                    atlasWidth_     = 0;
    int                                    atlasHeight_    = 0;
    bool                                   isUploadNeeded_ = false;
    bool                                   isFull_         = false;

    //アトラスの次に置く位置（棚に左から並べ、埋まったら次の棚）
    int penX_      = 1;
    int penY_      = 1;
    int rowHeight_ = 0;
  };

} // namespace Tako
