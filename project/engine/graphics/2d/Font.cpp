#include "Font.h"
#include "DX12Basic.h"
#include "Logger.h"
#include "Renderer.h"
#include "SrvManager.h"
#include "StringUtility.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <fstream>
#include <iterator>
#include <utility>

// imgui は Debug でしかリンクしないので、同じヘッダからこのファイル専用の実装を作る。
// 使わない static 関数の警告（C4505）は翻訳単位の終わりに出るので、pop の外で止める
#pragma warning(disable : 4505)
#pragma warning(push, 0)
#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#include "externals/imgui/imstb_truetype.h"
#pragma warning(pop)

namespace Tako {

  namespace {

    constexpr unsigned char kOnEdgeValue    = 128;                                               ///< 輪郭にあたる SDF の値
    constexpr float         kPixelDistScale = static_cast<float>(kOnEdgeValue) / Font::kSpread;  ///< アトラス 1px 離れるごとに SDF の値が変わる量

    /// <summary>
    /// キー → フォント。読めなかったキーは nullptr で覚え、毎フレーム読み直さない
    /// </summary>
    std::unordered_map<std::string, std::unique_ptr<Font>>& Cache() {
      static std::unordered_map<std::string, std::unique_ptr<Font>> cache;
      return cache;
    }

    int remainingNewGlyphs = 0;  ///< このフレームにあと何字の距離場を作れるか（Font::BeginFrame が戻す）

    constexpr char     kBakedMagic[4] = { 'T', 'S', 'D', 'F' };
    constexpr uint32_t kBakedVersion  = 1;

    /// <summary>
    /// 焼き込みフォントのファイルの先頭。
    /// 続けて BakedGlyph を glyphCount 個、Font::Kerning を kerningCount 個、R8 の画素を atlasWidth × atlasHeight 個並べる
    /// </summary>
    struct BakedHeader {
      char     magic[4];
      uint32_t version;
      float    bakeSize;  ///< 焼いたときの Font::kBakeSize。今の値と違うファイルは読まない（字の大きさと縁取りの計算が合わなくなる）
      int32_t  spread;    ///< 同じく Font::kSpread
      float    ascent;
      float    descent;
      float    lineGap;
      uint32_t atlasWidth;
      uint32_t atlasHeight;
      uint32_t glyphCount;
      uint32_t kerningCount;
    };

    struct BakedGlyph {
      char32_t    codepoint;  ///< 0 は、無い字の代わり（.notdef）
      Font::Glyph glyph;
    };

    // メモリの並びのままファイルへ書くので、メンバーを変えて大きさが変わったら kBakedVersion を上げる
    static_assert(sizeof(BakedHeader) == 44 && sizeof(Font::Glyph) == 40 && sizeof(BakedGlyph) == 44);

    std::string FilePath(const std::string& key) {
      return key.starts_with("EngineResources/") ? key : Font::kDirectory + key;
    }

    std::vector<unsigned char> ReadFile(const std::filesystem::path& path) {
      std::ifstream ifs(path, std::ios::binary);
      return ifs ? std::vector<unsigned char>(std::istreambuf_iterator<char>(ifs), {}) : std::vector<unsigned char>();
    }

    /// <summary>
    /// フォントファイルの中身から、stb が字を引くための情報を作る。info は fileData を指し続ける
    /// </summary>
    /// <returns>フォントとして読めなければ false</returns>
    bool InitFontInfo(stbtt_fontinfo& info, const std::vector<unsigned char>& fileData) {
      constexpr size_t kOffsetTableSize = 12;  ///< これより短いと、stb がファイルの外を読む
      if (fileData.size() < kOffsetTableSize) {
        return false;
      }
      const int offset = stbtt_GetFontOffsetForIndex(fileData.data(), 0);
      return offset >= 0 && stbtt_InitFont(&info, fileData.data(), offset) != 0;
    }

    /// <summary>
    /// カーニングの表を引くキー。グリフ番号は 16 ビットに収まる
    /// </summary>
    constexpr uint32_t KerningPair(int leftIndex, int rightIndex) {
      return (static_cast<uint32_t>(leftIndex) << 16) | (static_cast<uint32_t>(rightIndex) & 0xFFFF);
    }

    /// <summary>
    /// 字 1 つの距離場。左上が (offsetX, offsetY)（ベースライン上のペン位置から、下が正）
    /// </summary>
    struct GlyphSdf {
      std::vector<unsigned char> pixels;  ///< 空白など形の無い字は空
      int                        width   = 0;
      int                        height  = 0;
      int                        offsetX = 0;
      int                        offsetY = 0;
    };

    /// <summary>
    /// 字の輪郭を線分に直し、ピクセルごとに一番近い線分までの距離と内外を求める。
    /// stbtt_GetGlyphSDF は 3 次曲線を無視するので、CFF（.otf）のフォントでは使えない
    /// </summary>
    /// <param name="scale">フォントの単位 → アトラスの px</param>
    GlyphSdf MakeGlyphSdf(const stbtt_fontinfo& info, int glyph, float scale) {
      constexpr float kFlatness = 0.2f;  ///< 曲線を線分に直すときに許すずれ（アトラスの px）
      const int       spread    = Font::kSpread;

      GlyphSdf sdf;
      int      left   = 0;
      int      top    = 0;
      int      right  = 0;
      int      bottom = 0;
      stbtt_GetGlyphBitmapBox(&info, glyph, scale, scale, &left, &top, &right, &bottom);
      if (left == right || top == bottom) {
        return sdf;
      }

      stbtt_vertex* vertices       = nullptr;
      const int     vertexCount    = stbtt_GetGlyphShape(&info, glyph, &vertices);
      int*          contourLengths = nullptr;
      int           contourCount   = 0;
      stbtt__point* points         = stbtt_FlattenCurves(vertices, vertexCount, kFlatness / scale, &contourLengths, &contourCount, nullptr);
      stbtt_FreeShape(&info, vertices);
      if (!points) {
        return sdf;
      }

      sdf.offsetX = left - spread;
      sdf.offsetY = top - spread;
      sdf.width   = right - left + spread * 2;
      sdf.height  = bottom - top + spread * 2;

      // 輪郭は閉じた多角形の並び。フォントは上が正なので、左上が原点・下が正のビットマップの座標へ直す
      struct Segment {
        float ax, ay, bx, by;
      };
      std::vector<Segment> segments;
      for (int contour = 0, first = 0; contour < contourCount; first += contourLengths[contour++]) {
        const int count = contourLengths[contour];
        for (int i = 0, j = count - 1; i < count; j = i++) {
          const stbtt__point& a = points[first + j];
          const stbtt__point& b = points[first + i];
          segments.push_back({ a.x * scale - static_cast<float>(sdf.offsetX), -a.y * scale - static_cast<float>(sdf.offsetY),
                               b.x * scale - static_cast<float>(sdf.offsetX), -b.y * scale - static_cast<float>(sdf.offsetY) });
        }
      }
      STBTT_free(points, nullptr);
      STBTT_free(contourLengths, nullptr);

      // 距離（2 乗）。線分ごとに、spread だけ広げた範囲のピクセルだけを更新する（それより遠い所は値が頭打ちになる）
      const float        farthest = static_cast<float>((spread + 1) * (spread + 1));
      std::vector<float> distanceSq(static_cast<size_t>(sdf.width) * sdf.height, farthest);
      float* const       distances = distanceSq.data();
      for (const Segment& s : segments) {
        const int   minX     = (std::max)(0, static_cast<int>(std::floor((std::min)(s.ax, s.bx))) - spread);
        const int   maxX     = (std::min)(sdf.width - 1, static_cast<int>(std::ceil((std::max)(s.ax, s.bx))) + spread);
        const int   minY     = (std::max)(0, static_cast<int>(std::floor((std::min)(s.ay, s.by))) - spread);
        const int   maxY     = (std::min)(sdf.height - 1, static_cast<int>(std::ceil((std::max)(s.ay, s.by))) + spread);
        const float dx       = s.bx - s.ax;
        const float dy       = s.by - s.ay;
        const float lengthSq = dx * dx + dy * dy;
        for (int y = minY; y <= maxY; ++y) {
          float* const row = distances + static_cast<size_t>(y) * sdf.width;
          for (int x = minX; x <= maxX; ++x) {
            const float px = static_cast<float>(x) + 0.5f - s.ax;
            const float py = static_cast<float>(y) + 0.5f - s.ay;
            const float t  = lengthSq > 0.0f ? std::clamp((px * dx + py * dy) / lengthSq, 0.0f, 1.0f) : 0.0f;
            const float ex = px - dx * t;
            const float ey = py - dy * t;
            row[x] = (std::min)(row[x], ex * ex + ey * ey);
          }
        }
      }

      // 内外は行ごとに、ピクセルの中心の高さを横切る線分を左から数えて決める（巻き数が 0 でなければ内側）
      sdf.pixels.resize(distanceSq.size());
      std::vector<std::pair<float, int>> crossings;
      for (int y = 0; y < sdf.height; ++y) {
        const float centerY = static_cast<float>(y) + 0.5f;
        crossings.clear();
        for (const Segment& s : segments) {
          if ((s.ay <= centerY) != (s.by <= centerY)) {
            crossings.emplace_back(s.ax + (centerY - s.ay) * (s.bx - s.ax) / (s.by - s.ay), s.by > s.ay ? 1 : -1);
          }
        }
        std::ranges::sort(crossings);

        int    winding = 0;
        size_t next    = 0;
        for (int x = 0; x < sdf.width; ++x) {
          const float centerX = static_cast<float>(x) + 0.5f;
          while (next < crossings.size() && crossings[next].first <= centerX) {
            winding += crossings[next++].second;
          }
          const size_t index    = static_cast<size_t>(y) * sdf.width + x;
          const float  distance = std::sqrt(distances[index]);
          const float  value    = static_cast<float>(kOnEdgeValue) + (winding != 0 ? distance : -distance) * kPixelDistScale;
          sdf.pixels[index] = static_cast<unsigned char>(std::clamp(value, 0.0f, 255.0f));
        }
      }
      return sdf;
    }

    /// <summary>
    /// グリフ番号と送りだけを入れた字。四角は、距離場を置いたときに PlaceGlyph が入れる
    /// </summary>
    /// <param name="emScale">フォントの単位 → em を 1 とした値</param>
    Font::Glyph MakeGlyph(const stbtt_fontinfo& info, int index, float emScale) {
      Font::Glyph glyph;
      glyph.index = index;

      int advance = 0;
      stbtt_GetGlyphHMetrics(&info, index, &advance, nullptr);
      glyph.advance = static_cast<float>(advance) * emScale;
      return glyph;
    }

    /// <summary>
    /// 棚（左から 1px 空けて並べ、行が埋まったら次の行）から width × height の場所を取り、次に置く位置へ進める
    /// </summary>
    /// <returns>取った場所の左上（アトラスの px）。下がアトラスに収まるかは、呼ぶ側が確かめる</returns>
    std::pair<int, int> TakeShelfSpace(int& penX, int& penY, int& rowHeight, int atlasWidth, int width, int height) {
      if (penX + width + 1 > atlasWidth) {
        penX      = 1;
        penY     += rowHeight + 1;
        rowHeight = 0;
      }
      const std::pair<int, int> position(penX, penY);
      penX     += width + 1;
      rowHeight = (std::max)(rowHeight, height);
      return position;
    }

    /// <summary>
    /// 距離場をアトラスの画素の (x, y) へ写し、字の四角を glyph に入れる。uv はアトラスの px のまま入れる（NormalizeUv で割る）
    /// </summary>
    /// <param name="rowPitch">アトラスの画素の 1 行のバイト数</param>
    void PlaceGlyph(Font::Glyph& glyph, const GlyphSdf& sdf, unsigned char* atlasPixels, size_t rowPitch, int x, int y) {
      for (int row = 0; row < sdf.height; ++row) {
        std::memcpy(atlasPixels + static_cast<size_t>(y + row) * rowPitch + x, sdf.pixels.data() + static_cast<size_t>(row) * sdf.width, static_cast<size_t>(sdf.width));
      }
      glyph.uvMin  = { static_cast<float>(x), static_cast<float>(y) };
      glyph.uvMax  = { static_cast<float>(x + sdf.width), static_cast<float>(y + sdf.height) };
      glyph.offset = { static_cast<float>(sdf.offsetX) / Font::kBakeSize, static_cast<float>(sdf.offsetY) / Font::kBakeSize };
      glyph.size   = { static_cast<float>(sdf.width) / Font::kBakeSize, static_cast<float>(sdf.height) / Font::kBakeSize };
    }

    void NormalizeUv(Font::Glyph& glyph, int atlasWidth, int atlasHeight) {
      const Vector2 atlasSize = { static_cast<float>(atlasWidth), static_cast<float>(atlasHeight) };
      glyph.uvMin = { glyph.uvMin.x / atlasSize.x, glyph.uvMin.y / atlasSize.y };
      glyph.uvMax = { glyph.uvMax.x / atlasSize.x, glyph.uvMax.y / atlasSize.y };
    }

  } // namespace

  Font::Font() = default;

  Font::~Font() {
    SrvManager::GetInstance()->Free(srvIndex_);
  }

  Font* Font::Get(const std::string& key) {
    const std::string resolved = key.empty() ? std::string(kDefaultKey) : key;

    auto& cache = Cache();
    auto  it    = cache.find(resolved);
    if (it == cache.end()) {
      std::unique_ptr<Font> font(new Font());
      if (!font->Load(resolved)) {
        Logger::Log("Font not found or unreadable: " + resolved + "\n");
        font.reset();
      }
      it = cache.emplace(resolved, std::move(font)).first;
    }
    if (it->second) {
      return it->second.get();
    }
    return resolved == kDefaultKey ? nullptr : Get(kDefaultKey);
  }

  void Font::BeginFrame() {
    remainingNewGlyphs = kMaxNewGlyphsPerFrame;
  }

  void Font::Finalize() {
    Cache().clear();
  }

  float Font::GetPixelRange() {
    return 255.0f / kPixelDistScale;
  }

  Vector2 Font::GetUnitRange() const {
    return { GetPixelRange() / static_cast<float>(atlasWidth_), GetPixelRange() / static_cast<float>(atlasHeight_) };
  }

  bool Font::Load(const std::string& key) {
    // キーは UTF-8 なので、ワイドのパスにしてから開く（そのまま開くと、日本語の名前のファイルが読めない）
    const std::filesystem::path path = StringUtility::ConvertString(FilePath(key));
    if (key.ends_with(kBakedExtension)) {
      return LoadBaked(path);
    }

    fileData_ = ReadFile(path);
    info_     = std::make_unique<stbtt_fontinfo>();
    if (!InitFontInfo(*info_, fileData_)) {
      return false;
    }

    int ascent  = 0;
    int descent = 0;
    int lineGap = 0;
    stbtt_GetFontVMetrics(info_.get(), &ascent, &descent, &lineGap);
    emScale_ = stbtt_ScaleForMappingEmToPixels(info_.get(), 1.0f);
    ascent_  = static_cast<float>(ascent) * emScale_;
    descent_ = static_cast<float>(descent) * emScale_;
    lineGap_ = static_cast<float>(lineGap) * emScale_;

    return CreateAtlas(kAtlasSize, kAtlasSize);
  }

  bool Font::LoadBaked(const std::filesystem::path& path) {
    static_assert(sizeof(Kerning) == 8);

    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs) {
      return false;
    }
    const auto fileSize = static_cast<uint64_t>(ifs.tellg());
    ifs.seekg(0);

    BakedHeader header{};
    if (fileSize < sizeof(header) || !ifs.read(reinterpret_cast<char*>(&header), sizeof(header)) || std::memcmp(header.magic, kBakedMagic, sizeof(kBakedMagic)) != 0) {
      return false;
    }
    if (header.version != kBakedVersion || header.bakeSize != kBakeSize || header.spread != kSpread) {
      Logger::Log("Font: the baked font was made by a different version of the engine. Bake it again.\n");
      return false;
    }

    // 壊れたファイルの個数で大きなメモリを取らないよう、中身を読む前に全体の大きさを照らす
    constexpr uint32_t kMaxAtlasSide = D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION;
    const uint64_t     expectedSize  = sizeof(header) + static_cast<uint64_t>(header.glyphCount) * sizeof(BakedGlyph) + static_cast<uint64_t>(header.kerningCount) * sizeof(Kerning) +
                                       static_cast<uint64_t>(header.atlasWidth) * header.atlasHeight;
    if (header.atlasWidth == 0 || header.atlasWidth > kMaxAtlasSide || header.atlasHeight == 0 || header.atlasHeight > kMaxAtlasSide || expectedSize != fileSize) {
      return false;
    }

    std::vector<BakedGlyph> glyphs(header.glyphCount);
    kernings_.resize(header.kerningCount);
    ifs.read(reinterpret_cast<char*>(glyphs.data()), static_cast<std::streamsize>(glyphs.size() * sizeof(BakedGlyph)));
    ifs.read(reinterpret_cast<char*>(kernings_.data()), static_cast<std::streamsize>(kernings_.size() * sizeof(Kerning)));
    for (const BakedGlyph& baked : glyphs) {
      glyphs_.emplace(baked.codepoint, baked.glyph);
    }
    // FindGlyph が、焼いていない字の代わりを必ず引けるようにする
    glyphs_.try_emplace(0);

    ascent_  = header.ascent;
    descent_ = header.descent;
    lineGap_ = header.lineGap;

    if (!CreateAtlas(static_cast<int>(header.atlasWidth), static_cast<int>(header.atlasHeight))) {
      return false;
    }
    for (uint32_t y = 0; y < header.atlasHeight; ++y) {
      ifs.read(reinterpret_cast<char*>(pixels_) + static_cast<size_t>(y) * footprint_.Footprint.RowPitch, header.atlasWidth);
    }
    return static_cast<bool>(ifs);
  }

  bool Font::CreateAtlas(int width, int height) {
    atlasWidth_  = width;
    atlasHeight_ = height;

    DX12Basic*    dx12   = Renderer::GetInstance()->GetDX12Basic();
    ID3D12Device* device = dx12->GetDevice();

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width            = static_cast<UINT64>(width);
    desc.Height           = static_cast<UINT>(height);
    desc.DepthOrArraySize = 1;
    desc.MipLevels        = 1;
    desc.Format           = DXGI_FORMAT_R8_UNORM;
    desc.SampleDesc.Count = 1;

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&atlas_.resource)))) {
      return false;
    }
    atlas_.state = D3D12_RESOURCE_STATE_COPY_DEST;
    atlas_->SetName(L"FontAtlas");

    UINT64 uploadSize = 0;
    device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint_, nullptr, nullptr, &uploadSize);
    uploadBuffer_ = dx12->MakeBufferResource(uploadSize);
    uploadBuffer_->Map(0, nullptr, reinterpret_cast<void**>(&pixels_));
    std::memset(pixels_, 0, uploadSize);

    srvIndex_ = SrvManager::GetInstance()->Allocate();
    if (srvIndex_ == SrvManager::kInvalidIndex) {
      return false;
    }
    SrvManager::GetInstance()->CreateSRVForTexture2D(srvIndex_, atlas_.Get(), desc.Format, 1);

    // 字が 1 つも無くても、最初の Upload で読み取り状態へ移す
    isUploadNeeded_ = true;
    return true;
  }

  const Font::Glyph* Font::FindGlyph(char32_t codepoint) {
    if (const auto it = glyphs_.find(codepoint); it != glyphs_.end()) {
      return &it->second;
    }
    if (!info_) {
      // 焼いていない字は、無い字の代わり（キー 0）で描く
      return &glyphs_.find(0)->second;
    }
    if (remainingNewGlyphs <= 0) {
      return nullptr;
    }

    Glyph glyph = MakeGlyph(*info_, stbtt_FindGlyphIndex(info_.get(), static_cast<int>(codepoint)), emScale_);

    const GlyphSdf sdf = isFull_ ? GlyphSdf{} : MakeGlyphSdf(*info_, glyph.index, emScale_ * kBakeSize);
    if (!sdf.pixels.empty()) {
      --remainingNewGlyphs;

      const auto [x, y] = TakeShelfSpace(penX_, penY_, rowHeight_, atlasWidth_, sdf.width, sdf.height);
      // ponytail: アトラスは 1 枚だけ（全角で約 1100 字）。あふれた字は描かない。足りなくなったら、字数で高さが決まる焼き込みフォントにする
      if (y + sdf.height + 1 > atlasHeight_) {
        isFull_ = true;
        Logger::Log("Font: the glyph atlas is full. New characters are not drawn.\n");
      }
      else {
        PlaceGlyph(glyph, sdf, pixels_, footprint_.Footprint.RowPitch, x, y);
        NormalizeUv(glyph, atlasWidth_, atlasHeight_);
        isUploadNeeded_ = true;
      }
    }

    return &glyphs_.emplace(codepoint, glyph).first->second;
  }

  void Font::Upload() {
    if (!isUploadNeeded_) {
      return;
    }
    isUploadNeeded_ = false;

    DX12Basic* dx12 = Renderer::GetInstance()->GetDX12Basic();
    dx12->GetContext().Transition(atlas_, D3D12_RESOURCE_STATE_COPY_DEST);

    D3D12_TEXTURE_COPY_LOCATION destination{};
    destination.pResource        = atlas_.Get();
    destination.Type             = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    destination.SubresourceIndex = 0;

    D3D12_TEXTURE_COPY_LOCATION source{};
    source.pResource       = uploadBuffer_.Get();
    source.Type            = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    source.PlacedFootprint = footprint_;

    // ponytail: 全面を送る（フォントファイルは 4MB、新しい字が出たフレームだけ）。重ければ足した行だけにする
    dx12->GetCommandList()->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    dx12->GetContext().Transition(atlas_, D3D12_RESOURCE_STATE_GENERIC_READ);

    // 焼き込みフォントは後から字が増えないので、アトラスと同じ大きさの写しは送ったら返す
    if (!info_) {
      pixels_ = nullptr;
      dx12->ReleaseAfterFrame(std::move(uploadBuffer_));
    }
  }

  float Font::GetKerning(const Glyph& left, const Glyph& right) const {
    if (info_) {
      return static_cast<float>(stbtt_GetGlyphKernAdvance(info_.get(), left.index, right.index)) * emScale_;
    }
    const uint32_t pair = KerningPair(left.index, right.index);
    const auto     it   = std::ranges::lower_bound(kernings_, pair, {}, &Kerning::pair);
    return it != kernings_.end() && it->pair == pair ? it->value : 0.0f;
  }

#ifdef TAKO_EDITOR
  bool Font::Bake(const std::filesystem::path& sourcePath, std::u32string_view characters, bool allGlyphs, const std::filesystem::path& outputPath, std::string& message,
                  BakeProgress* progress) {
    constexpr int kMaxAtlasHeight = D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION;
    constexpr int kMaxCodepoint   = 0x10FFFF;

    const auto    startTime = std::chrono::steady_clock::now();
    BakeProgress  unusedProgress;
    BakeProgress& state = progress ? *progress : unusedProgress;

    const std::vector<unsigned char> fileData = ReadFile(sourcePath);
    stbtt_fontinfo                   info{};
    if (!InitFontInfo(info, fileData)) {
      message = "the source is not a font file that can be read (.ttf / .otf)";
      return false;
    }
    const float emScale = stbtt_ScaleForMappingEmToPixels(&info, 1.0f);

    // 焼く字：重複と制御文字を除く。空白は一覧に無くても焼く（無いと、無い字の代わりの形で出る）
    constexpr std::u32string_view kAlwaysBaked = U"\t 　";
    std::vector<char32_t>         codes(characters.begin(), characters.end());
    codes.insert(codes.end(), kAlwaysBaked.begin(), kAlwaysBaked.end());
    if (allGlyphs) {
      for (int code = U' '; code <= kMaxCodepoint; ++code) {
        if (stbtt_FindGlyphIndex(&info, code) != 0) {
          codes.push_back(static_cast<char32_t>(code));
        }
      }
    }
    std::ranges::sort(codes);
    codes.erase(std::unique(codes.begin(), codes.end()), codes.end());
    std::erase_if(codes, [](char32_t code) { return (code < U' ' && code != U'\t') || code == 0xFEFF; });

    std::vector<BakedGlyph>    glyphs;
    std::vector<unsigned char> pixels;  ///< 幅 kBakedAtlasWidth。字を置くたびに下へ伸ばす
    int                        penX      = 1;
    int                        penY      = 1;
    int                        rowHeight = 0;

    // グリフ番号から字を作って置く。アトラスの高さの上限を越えたら false
    const auto bakeGlyph = [&](char32_t codepoint, int index) {
      Glyph          glyph = MakeGlyph(info, index, emScale);
      const GlyphSdf sdf   = MakeGlyphSdf(info, index, emScale * kBakeSize);
      if (!sdf.pixels.empty()) {
        const auto [x, y] = TakeShelfSpace(penX, penY, rowHeight, kBakedAtlasWidth, sdf.width, sdf.height);
        const int bottom  = y + sdf.height + 1;
        if (bottom > kMaxAtlasHeight) {
          return false;
        }
        pixels.resize((std::max)(pixels.size(), static_cast<size_t>(bottom) * kBakedAtlasWidth));
        PlaceGlyph(glyph, sdf, pixels.data(), kBakedAtlasWidth, x, y);
      }
      glyphs.push_back({ codepoint, glyph });
      return true;
    };

    // 無い字の代わり（キー 0）。フォントファイルは無い字をグリフ番号 0 の形で描くので、文字コードを通さず番号 0 から作る
    bakeGlyph(0, 0);

    state.step  = "Glyphs";
    state.total = static_cast<int>(codes.size());
    int missingCount = 0;
    for (const char32_t code : codes) {
      if (state.isCanceled) {
        message = "canceled";
        return false;
      }
      const int index = stbtt_FindGlyphIndex(&info, static_cast<int>(code));
      if (index == 0) {
        // 選ばれていないのに足した空白は、無くても数えない
        if (kAlwaysBaked.find(code) == std::u32string_view::npos) {
          ++missingCount;
        }
      }
      else if (!bakeGlyph(code, index)) {
        message = std::format("too many characters: the atlas would be taller than {} px. Select fewer characters", kMaxAtlasHeight);
        return false;
      }
      ++state.done;
    }

    const int atlasHeight = penY + rowHeight + 1;
    pixels.resize(static_cast<size_t>(atlasHeight) * kBakedAtlasWidth);
    for (BakedGlyph& baked : glyphs) {
      NormalizeUv(baked.glyph, kBakedAtlasWidth, atlasHeight);
    }

    // カーニング：焼いた字の全ての組を引き、0 でない物だけ持つ。番号の昇順に回すので、pair の昇順に並ぶ
    std::vector<Kerning> kernings;
    if (info.gpos || info.kern) {
      std::vector<int> indices;
      indices.reserve(glyphs.size());
      for (const BakedGlyph& baked : glyphs) {
        indices.push_back(baked.glyph.index);
      }
      std::ranges::sort(indices);
      indices.erase(std::unique(indices.begin(), indices.end()), indices.end());

      state.done  = 0;
      state.total = static_cast<int>(indices.size());
      state.step  = "Kerning";
      for (const int left : indices) {
        if (state.isCanceled) {
          message = "canceled";
          return false;
        }
        for (const int right : indices) {
          if (const int advance = stbtt_GetGlyphKernAdvance(&info, left, right)) {
            kernings.push_back({ KerningPair(left, right), static_cast<float>(advance) * emScale });
          }
        }
        ++state.done;
      }
    }

    int ascent  = 0;
    int descent = 0;
    int lineGap = 0;
    stbtt_GetFontVMetrics(&info, &ascent, &descent, &lineGap);

    BakedHeader header{};
    std::memcpy(header.magic, kBakedMagic, sizeof(kBakedMagic));
    header.version      = kBakedVersion;
    header.bakeSize     = kBakeSize;
    header.spread       = kSpread;
    header.ascent       = static_cast<float>(ascent) * emScale;
    header.descent      = static_cast<float>(descent) * emScale;
    header.lineGap      = static_cast<float>(lineGap) * emScale;
    header.atlasWidth   = kBakedAtlasWidth;
    header.atlasHeight  = static_cast<uint32_t>(atlasHeight);
    header.glyphCount   = static_cast<uint32_t>(glyphs.size());
    header.kerningCount = static_cast<uint32_t>(kernings.size());

    // 途中まで書いたファイルを読まれないよう、別の名前で書き終えてから置き換える
    state.step = "Writing";
    std::filesystem::path temporaryPath = outputPath;
    temporaryPath += L".tmp";
    {
      std::ofstream ofs(temporaryPath, std::ios::binary);
      ofs.write(reinterpret_cast<const char*>(&header), sizeof(header));
      ofs.write(reinterpret_cast<const char*>(glyphs.data()), static_cast<std::streamsize>(glyphs.size() * sizeof(BakedGlyph)));
      ofs.write(reinterpret_cast<const char*>(kernings.data()), static_cast<std::streamsize>(kernings.size() * sizeof(Kerning)));
      ofs.write(reinterpret_cast<const char*>(pixels.data()), static_cast<std::streamsize>(pixels.size()));
      if (!ofs) {
        message = "could not write the file";
        return false;
      }
    }
    std::error_code error;
    std::filesystem::rename(temporaryPath, outputPath, error);
    if (error) {
      std::filesystem::remove(temporaryPath, error);
      message = "could not replace the file (is it open in another program?)";
      return false;
    }

    const std::chrono::duration<float> elapsed = std::chrono::steady_clock::now() - startTime;
    message = std::format("{:.1f} s, {} characters ({} are not in the font), atlas {}x{}, {} kerning pairs", elapsed.count(), glyphs.size() - 1, missingCount,
                          kBakedAtlasWidth, atlasHeight, kernings.size());
    return true;
  }

  bool Font::IsCached(const std::string& key) {
    return Cache().contains(key);
  }
#endif // TAKO_EDITOR

} // namespace Tako
