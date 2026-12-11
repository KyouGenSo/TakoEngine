#include "AssetBrowser.h"
#include "AnimationClip.h"
#include "CameraAnimation.h"
#include "DebugUIManager.h"
#include "Font.h"
#include "ImGuiManager.h"
#include "TextureManager.h"
#include "UILayout.h"
#include "WinApp.h"
#include "EnginePaths.h"
#include "StringUtility.h"
#include "NewScript.h"
#include "Script.h"
#include "TypeRegistry.h"

#include "imgui_internal.h"

#include <commdlg.h>
#include <shellapi.h>
#include <wrl/client.h>

#include <json.hpp>

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <format>
#include <fstream>
#include <future>
#include <map>
#include <string_view>
#include <system_error>
#include <unordered_map>

namespace Tako {

  namespace {
    namespace fs = std::filesystem;

    using LogType = DebugUIManager::LogType;

    constexpr const char* kGameRoot   = "resources";
    constexpr const char* kScriptRoot = "Script";  // C++ スクリプトの置き場所（作業ディレクトリ＝ゲームのプロジェクトのフォルダからの相対）

    constexpr float kTreeInitialWidth = 200.0f;
    constexpr float kMinThumbnailSize = 32.0f;
    constexpr float kMaxThumbnailSize = 256.0f;
    constexpr float kIconPaddingRatio = 0.12f;                           // アイコン周囲の余白（サムネイルサイズ比）
    constexpr float kLargeIconRatio   = 0.8f;                            // 種類のアイコンの大きさ（余白を除いた枠の高さ比）
    constexpr ImU32 kFolderColor      = IM_COL32(214, 172, 92, 255);

    // ponytail: 1 フレームの読み込み枚数上限。大きい画像が多く引っかかるなら非同期読み込みへ
    constexpr int kMaxThumbnailLoadsPerFrame = 4;

    /// <summary>
    /// 種類のファイルを探すフォルダ（作業ディレクトリから、末尾 /）。keepDir なら値はフォルダ込みのパス、でなければフォルダからの相対
    /// </summary>
    struct AssetRoot {
      std::string_view dir;
      bool             keepDir = false;
    };

    using AssetFilter = bool (*)(const fs::path& path);

    struct AssetKind {
      std::string_view              name;
      std::vector<AssetRoot>        roots;
      std::vector<std::string_view> extensions;               ///< ファイル名の末尾と比べる（".mat.json" のように 2 段のものもある）
      bool                          keepExtension = false;    ///< 値に拡張子を残す（ファイル名で読む種類）
      AssetFilter                   accepts       = nullptr;  ///< フォルダと拡張子が合ったファイルを、中身で絞る（null なら絞らない）
    };

    // TextureManager は小文字 ".dds" 以外を WIC で読むので、拡張子は大文字小文字を区別して比べる
    const std::vector<std::string_view> kImageExtensions = { ".png", ".jpg", ".jpeg", ".bmp", ".dds" };

    /// <summary>
    /// .gltf / .glb にメッシュが入っているか（無ければアニメーションだけのファイル）。読めないファイルは true
    /// </summary>
    bool GltfHasMeshes(const fs::path& path) {
      struct Entry {
        fs::file_time_type time;
        bool               hasMeshes;
      };
      // 一覧とアイコンから毎フレーム聞かれるので、更新時刻が同じ間は読み直さない
      static std::unordered_map<std::wstring, Entry> cache;

      std::error_code          ec;
      const fs::file_time_type time = fs::last_write_time(path, ec);
      if (ec) {
        return true;
      }
      const std::wstring key = path.generic_wstring();
      if (const auto it = cache.find(key); it != cache.end() && it->second.time == time) {
        return it->second.hasMeshes;
      }

      // ponytail: バッファーを埋め込んだ大きい .gltf は、最初の 1 回の読みが重い。一覧が詰まるなら、SAX で meshes のキーだけ見る
      std::ifstream file(path, std::ios::binary);
      std::string   text;
      if (path.extension() == L".glb") {
        // GLB は 12 バイトのヘッダーの後に、JSON のチャンク（長さ・種類・中身）が続く
        constexpr uint32_t kGlbMagic  = 0x46546C67;  // "glTF"
        constexpr uint32_t kJsonChunk = 0x4E4F534A;  // "JSON"
        uint32_t           header[5]  = {};
        file.read(reinterpret_cast<char*>(header), sizeof(header));
        if (!file || header[0] != kGlbMagic || header[4] != kJsonChunk || header[3] > fs::file_size(path, ec)) {
          return true;
        }
        text.resize(header[3]);
        file.read(text.data(), static_cast<std::streamsize>(text.size()));
      } else {
        text.assign(std::istreambuf_iterator<char>(file), {});
      }
      const nlohmann::json document = nlohmann::json::parse(text, nullptr, false);
      // 書き出しの途中かもしれないので、読めなかった結果は覚えない
      if (!document.is_object()) {
        return true;
      }
      const auto meshes    = document.find("meshes");
      const bool hasMeshes = meshes != document.end() && !meshes->empty();
      cache[key]           = { time, hasMeshes };
      return hasMeshes;
    }

    bool IsGltf(const fs::path& path) {
      return path.extension() == L".gltf" || path.extension() == L".glb";
    }

    bool IsModelFile(const fs::path& path) {
      return !IsGltf(path) || GltfHasMeshes(path);
    }

    bool IsAnimationOnlyFile(const fs::path& path) {
      return IsGltf(path) && !GltfHasMeshes(path);
    }

    // フォルダは TakoFramework が TextureManager・Audio に渡すもの、ModelBasic・MaterialLibrary・Prefab・BaseScene・EmitterManager・PostEffectManager が読むものと同じ。
    // Texture の resources/Model/ は、モデルの隣に置いた画像（値は TextureManager::GetFilePath がそのまま読むパス）
    // ModelAnimation は、モデルの隣に置いたアニメーションだけの glTF（値は Model::SetAnimationFiles に渡すパス）
    const AssetKind kAssetKinds[] = {
      { "Texture",           { { "resources/Texture/" }, { "EngineResources/", true }, { "resources/Model/", true } }, kImageExtensions, true },
      { "Cubemap",           { { "resources/Texture/" }, { "EngineResources/", true } }, { ".dds" }, true },
      { "Model",             { { "resources/Model/" }, { "EngineResources/Model/", true } }, { ".gltf", ".glb", ".obj", ".fbx" }, true, IsModelFile },
      { "ModelAnimation",    { { "resources/Model/" } }, { ".gltf", ".glb" }, true, IsAnimationOnlyFile },
      { "Material",          { { "resources/Materials/" } }, { ".mat.json" } },
      { "Scene",             { { "resources/Json/Scenes/" } }, { ".scene.json" } },
      { "Prefab",            { { "resources/Json/Prefabs/" } }, { ".prefab.json" } },
      { "ParticlePreset",    { { "resources/Json/ParticlePresets/Presets/" } }, { ".json" } },
      { "AnimationClip",     { { AnimationClip::kDirectory } }, { ".json" } },
      { "CameraAnimation",   { { CameraAnimation::kDirectory } }, { ".json" } },
      { "UILayout",          { { UILayout::kDirectory } }, { ".json" } },
      { "PostEffectProfile", { { "resources/Json/PostEffects/" } }, { ".json" } },
      { "BehaviorTree",      { { "resources/Json/BT/" } }, { ".json" } },
      { "Sound",             { { "resources/Sound/" } }, { ".wav", ".mp3" }, true },
      { "Font",              { { Font::kDirectory }, { EnginePaths::kEngineFonts, true } }, { ".ttf", ".otf", Font::kBakedExtension }, true },
      { "Script",            { { "Script/" } }, { ".h", ".cpp" } },
    };

    const AssetKind* FindAssetKind(std::string_view name) {
      const auto it = std::ranges::find(kAssetKinds, name, &AssetKind::name);
      return it != std::end(kAssetKinds) ? &*it : nullptr;
    }

    std::map<std::string, std::function<void(const std::string&)>, std::less<>>& AssetOpeners() {
      static std::map<std::string, std::function<void(const std::string&)>, std::less<>> openers;
      return openers;
    }

    /// <summary>
    /// fileName の末尾に合う拡張子。合わなければ空
    /// </summary>
    std::string_view MatchExtension(const AssetKind& kind, std::string_view fileName) {
      for (std::string_view extension : kind.extensions) {
        if (fileName.size() > extension.size() && fileName.ends_with(extension)) {
          return extension;
        }
      }
      return {};
    }

    constexpr const char* kRenamePopup = "Rename##AssetBrowser";
    constexpr const char* kDeletePopup = "Delete##AssetBrowser";

    constexpr size_t      kMaxDeleteListLines = 10;  // 確認モーダルに並べるパスの上限（超えた分は件数だけ出す）
    constexpr const char* kReadOnlyWarning    = "Assets: EngineResources is a build-time copy and cannot be modified";

    /// <summary>
    /// imgui.ini に保存する状態。ini は AssetBrowser の破棄後（DestroyContext 時）にも書き出されるため外に持つ
    /// </summary>
    struct SavedState {
      std::string currentDir;
      float       thumbnailSize;
    };
    SavedState savedState;

    std::string ToUtf8(const fs::path& path) {
      return StringUtility::ConvertString(path.generic_wstring());
    }

    fs::path FromUtf8(const std::string& text) {
      return fs::path(StringUtility::ConvertString(text));
    }

    bool LessIgnoreCase(const std::string& a, const std::string& b) {
      return _stricmp(a.c_str(), b.c_str()) < 0;
    }

    bool IsSameOrAncestor(const fs::path& ancestor, const fs::path& path) {
      return std::mismatch(ancestor.begin(), ancestor.end(), path.begin(), path.end()).first == ancestor.end();
    }

    const fs::path& EngineRootPath() {
      // kEngineRoot は末尾 "/" 付きのため、要素比較用に除く
      static const fs::path path = fs::path(EnginePaths::kEngineRoot).parent_path();
      return path;
    }

    /// <summary>
    /// EngineResources 配下か（ビルド時に robocopy で作られるコピーのため変更しても元に反映されない）
    /// </summary>
    bool IsEngineCopy(const fs::path& path) {
      return IsSameOrAncestor(EngineRootPath(), path);
    }

    /// <summary>
    /// 既に存在する場合は "name (n).ext" の空き番号を探す
    /// </summary>
    fs::path MakeUniquePath(const fs::path& path) {
      std::error_code ec;
      fs::path        candidate = path;
      for (int n = 1; fs::exists(candidate, ec); ++n) {
        candidate = path.parent_path() / std::format(L"{} ({}){}", path.stem().wstring(), n, path.extension().wstring());
      }
      return candidate;
    }

    /// <summary>
    /// from 配下のパスを to 配下へ付け替える（リネーム後の表示中フォルダ・選択の追従用）
    /// </summary>
    fs::path Rebase(const fs::path& path, const fs::path& from, const fs::path& to) {
      return path == from ? to : to / path.lexically_relative(from);
    }

    fs::path AbsolutePath(const fs::path& path) {
      std::error_code ec;
      fs::path        absolute = fs::absolute(path, ec);
      return absolute.make_preferred();
    }

    /// <summary>
    /// 親フォルダをエクスプローラーで開き、path を選択状態にする
    /// </summary>
    void ShowInExplorer(const fs::path& path) {
      const std::wstring arguments = L"/select,\"" + AbsolutePath(path).wstring() + L"\"";
      ShellExecuteW(nullptr, L"open", L"explorer.exe", arguments.c_str(), nullptr, SW_SHOWNORMAL);
    }

    /// <summary>
    /// シーンの Actor のファイルを入れるフォルダー（名前.scene.json → 名前.scene）。path がシーンのファイルでなければ空
    /// </summary>
    fs::path SceneFolderOf(const fs::path& path) {
      return path.filename().wstring().ends_with(L".scene.json") ? fs::path(path).replace_extension() : fs::path();
    }

    /// <summary>
    /// シーンの Actor のファイルを入れるフォルダーか。中身はエディタが書くので、一覧と木には出さない
    /// </summary>
    bool IsSceneFolder(const fs::directory_entry& item) {
      std::error_code ec;
      return item.is_directory(ec) && item.path().extension() == L".scene";
    }

    /// <summary>
    /// 大きいアイコン 1 字を [min, max] の中央に描く（icon は ImGuiManager::kLargeIcons にある字）
    /// </summary>
    void DrawLargeIcon(ImDrawList* drawList, const char* icon, ImU32 color, const ImVec2& min, const ImVec2& max) {
      ImFont*      font = ImGuiManager::GetLargeIconFont();
      const float  size = (max.y - min.y) * kLargeIconRatio;
      const ImVec2 textSize = font->CalcTextSizeA(size, FLT_MAX, 0.0f, icon);
      drawList->AddText(font, size, ImVec2((min.x + max.x - textSize.x) * 0.5f, (min.y + max.y - textSize.y) * 0.5f), color, icon);
    }

    /// <summary>
    /// 縦横比を保って [min, max] の中央に収める
    /// </summary>
    void DrawFitImage(ImDrawList* drawList, ImTextureID texture, float textureWidth, float textureHeight, const ImVec2& min, const ImVec2& max) {
      const float  scale = (std::min)((max.x - min.x) / textureWidth, (max.y - min.y) / textureHeight);
      const ImVec2 half(textureWidth * scale * 0.5f, textureHeight * scale * 0.5f);
      const ImVec2 center((min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f);
      drawList->AddImage(texture, ImVec2(center.x - half.x, center.y - half.y), ImVec2(center.x + half.x, center.y + half.y));
    }

    bool HasExtension(const fs::path& path, std::initializer_list<std::wstring_view> extensions) {
      const std::wstring extension = path.extension().wstring();
      return std::ranges::any_of(extensions, [&](std::wstring_view candidate) { return _wcsicmp(extension.c_str(), candidate.data()) == 0; });
    }

    bool IsSourceFile(const fs::path& path) {
      return HasExtension(path, { L".h", L".hpp", L".cpp", L".hlsl", L".hlsli" });
    }

    // 種類ごとのアイコン（ImGuiManager::kLargeIcons にある字）。上から順に比べ、最初に合った種類を使う
    constexpr std::pair<std::string_view, const char*> kKindIcons[] = {
      { "Model",             ICON_FA_CUBE },
      { "ModelAnimation",    ICON_FA_PERSON_RUNNING },
      { "Material",          ICON_FA_PALETTE },
      { "Scene",             ICON_FA_MOUNTAIN_SUN },
      { "Prefab",            ICON_FA_CUBES },
      { "ParticlePreset",    ICON_FA_WAND_MAGIC_SPARKLES },
      { "AnimationClip",     ICON_FA_PERSON_RUNNING },
      { "CameraAnimation",   ICON_FA_VIDEO },
      { "UILayout",          ICON_FA_TABLE_COLUMNS },
      { "PostEffectProfile", ICON_FA_FILM },
      { "BehaviorTree",      ICON_FA_DIAGRAM_PROJECT },
      { "Sound",             ICON_FA_MUSIC },
      { "Font",              ICON_FA_FONT },
      { "Texture",           ICON_FA_IMAGE },
    };

    /// <summary>
    /// ファイルの種類を表すアイコン。アセットの種類に合わなければ拡張子で決める
    /// </summary>
    const char* FileIcon(const fs::path& path) {
      for (const auto& [kind, icon] : kKindIcons) {
        if (ToAssetValue(kind, path)) {
          return icon;
        }
      }
      if (IsSourceFile(path)) {
        // 一覧では名前が途中で切れるので、同じ名前のヘッダーとソースをアイコンで見分ける
        return HasExtension(path, { L".h", L".hpp", L".hlsli" }) ? ICON_FA_FILE_LINES : ICON_FA_FILE_CODE;
      }
      if (HasExtension(path, { L".ttf", L".otf", L".sdffont" })) {
        return ICON_FA_FONT;
      }
      return HasExtension(path, { L".json", L".txt", L".ini" }) ? ICON_FA_FILE_LINES : ICON_FA_FILE;
    }

    /// <summary>
    /// 開く処理が登録された種類のファイルなら、それで開く
    /// </summary>
    /// <returns>そういう種類でなければ false</returns>
    bool OpenInRegisteredEditor(const fs::path& path) {
      for (const AssetKind& kind : kAssetKinds) {
        const auto opener = AssetOpeners().find(kind.name);
        if (opener == AssetOpeners().end()) {
          continue;
        }
        if (const std::optional<std::string> value = ToAssetValue(kind.name, path)) {
          opener->second(*value);
          return true;
        }
      }
      return false;
    }

    /// <summary>
    /// ファイル名（拡張子なし）と同じ名前の、作れる Script の型。.h / .cpp 以外か、見つからなければ nullptr
    /// </summary>
    const TypeInfo* FindScriptType(const fs::path& path) {
      if (!HasExtension(path, { L".h", L".cpp" })) {
        return nullptr;
      }
      const TypeInfo* type = TypeRegistry::GetInstance()->Find(ToUtf8(path.stem()));
      return type && type->create && type->IsChildOf(Script::StaticType()) ? type : nullptr;
    }

    /// <summary>
    /// IDispatch のメンバーを名前で呼ぶ（引数は 1 つまで）
    /// </summary>
    bool InvokeByName(IDispatch* target, const wchar_t* name, WORD flags, VARIANT* result, VARIANT* argument = nullptr) {
      DISPID   id      = 0;
      LPOLESTR names[] = { const_cast<LPOLESTR>(name) };
      if (FAILED(target->GetIDsOfNames(IID_NULL, names, 1, LOCALE_USER_DEFAULT, &id))) {
        return false;
      }
      DISPPARAMS parameters{ argument, nullptr, argument ? 1u : 0u, 0u };
      return SUCCEEDED(target->Invoke(id, IID_NULL, LOCALE_USER_DEFAULT, flags, &parameters, result, nullptr, nullptr));
    }

    Microsoft::WRL::ComPtr<IDispatch> GetDispatchByName(IDispatch* target, const wchar_t* name, VARIANT* argument = nullptr) {
      VARIANT result;
      VariantInit(&result);
      Microsoft::WRL::ComPtr<IDispatch> out;
      if (InvokeByName(target, name, DISPATCH_METHOD | DISPATCH_PROPERTYGET, &result, argument) && result.vt == VT_DISPATCH && result.pdispVal) {
        out.Attach(result.pdispVal);
        return out;
      }
      VariantClear(&result);
      return out;
    }

    /// <summary>
    /// 実行中の VS（ROT の "!VisualStudio.DTE."）のうち、path をプロジェクトに含むものの DTE で開く。プロジェクトの一員として開くので IntelliSense が効く
    /// </summary>
    /// <returns>そういう VS が無ければ false</returns>
    bool OpenInVisualStudio(const fs::path& path, int line) {
      using Microsoft::WRL::ComPtr;
      ComPtr<IRunningObjectTable> table;
      ComPtr<IEnumMoniker>        monikers;
      ComPtr<IBindCtx>            context;
      if (FAILED(GetRunningObjectTable(0, &table)) || FAILED(table->EnumRunning(&monikers)) || FAILED(CreateBindCtx(0, &context))) {
        return false;
      }

      const std::wstring file = AbsolutePath(path).wstring();
      ComPtr<IMoniker>   moniker;
      while (monikers->Next(1, &moniker, nullptr) == S_OK) {
        LPOLESTR   displayName = nullptr;
        const bool isDte       = SUCCEEDED(moniker->GetDisplayName(context.Get(), nullptr, &displayName)) && std::wstring_view(displayName).starts_with(L"!VisualStudio.DTE.");
        CoTaskMemFree(displayName);
        ComPtr<IUnknown>  object;
        ComPtr<IDispatch> dte;
        if (!isDte || FAILED(table->GetObject(moniker.Get(), &object)) || FAILED(object.As(&dte))) {
          continue;
        }

        VARIANT fileArgument;
        fileArgument.vt      = VT_BSTR;
        fileArgument.bstrVal = SysAllocString(file.c_str());
        bool                    isOpened = false;
        const ComPtr<IDispatch> solution = GetDispatchByName(dte.Get(), L"Solution");
        if (solution && GetDispatchByName(solution.Get(), L"FindProjectItem", &fileArgument)) {
          const ComPtr<IDispatch> operations = GetDispatchByName(dte.Get(), L"ItemOperations");
          VARIANT                 window;
          VariantInit(&window);
          isOpened = operations && InvokeByName(operations.Get(), L"OpenFile", DISPATCH_METHOD, &window, &fileArgument);
          VariantClear(&window);
          if (isOpened && line > 0) {
            const ComPtr<IDispatch> document  = GetDispatchByName(dte.Get(), L"ActiveDocument");
            const ComPtr<IDispatch> selection = document ? GetDispatchByName(document.Get(), L"Selection") : nullptr;
            VARIANT                 lineArgument;
            lineArgument.vt   = VT_I4;
            lineArgument.lVal = line;
            if (selection) {
              InvokeByName(selection.Get(), L"GotoLine", DISPATCH_METHOD, nullptr, &lineArgument);
            }
          }
          if (const ComPtr<IDispatch> mainWindow = isOpened ? GetDispatchByName(dte.Get(), L"MainWindow") : nullptr) {
            // 前面にいるこのプロセスが許可しないと、VS は自分を前に出せない
            AllowSetForegroundWindow(ASFW_ANY);
            InvokeByName(mainWindow.Get(), L"Activate", DISPATCH_METHOD, nullptr);
          }
        }
        VariantClear(&fileArgument);
        if (isOpened) {
          return true;
        }
      }
      return false;
    }

    void* SettingsReadOpen(ImGuiContext*, ImGuiSettingsHandler*, const char*) {
      return &savedState;
    }

    void SettingsReadLine(ImGuiContext*, ImGuiSettingsHandler*, void*, const char* line) {
      constexpr std::string_view kCurrentDirKey = "CurrentDir=";
      const std::string_view     text(line);
      float                      size = 0.0f;
      if (text.starts_with(kCurrentDirKey)) {
        savedState.currentDir = text.substr(kCurrentDirKey.size());
      }
      else if (sscanf_s(line, "ThumbnailSize=%f", &size) == 1) {
        savedState.thumbnailSize = std::clamp(size, kMinThumbnailSize, kMaxThumbnailSize);
      }
    }

    void SettingsWriteAll(ImGuiContext*, ImGuiSettingsHandler* handler, ImGuiTextBuffer* buffer) {
      buffer->appendf("[%s][State]\n", handler->TypeName);
      buffer->appendf("CurrentDir=%s\n", savedState.currentDir.c_str());
      buffer->appendf("ThumbnailSize=%.0f\n\n", savedState.thumbnailSize);
    }
  }

  void OpenWithShell(const std::filesystem::path& path) {
    const HINSTANCE result = ShellExecuteW(nullptr, L"open", AbsolutePath(path).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    // 戻り値は互換のため HINSTANCE 型だが、32 以下はエラーコード
    const INT_PTR code = reinterpret_cast<INT_PTR>(result);
    if (code <= 32) {
      LogToConsole(std::format("Failed to open {} (ShellExecute error {})", ToUtf8(path), code), LogType::Warning);
    }
  }

  void OpenSourceFile(const std::filesystem::path& path, int line) {
    if (!OpenInVisualStudio(path, line)) {
      OpenWithShell(path);
    }
  }

  void OpenScriptFile(std::string_view typeName) {
    const fs::path path = ToAssetPath("Script", typeName);
    if (path.empty()) {
      LogToConsole(std::format("Script file not found: {}/**/{}.h", kScriptRoot, typeName), LogType::Warning);
      return;
    }
    OpenSourceFile(path);
  }

  void RunAssetFilterSelfTest() {
    const fs::path root = fs::temp_directory_path() / "TakoAssetFilterSelfTest";
    fs::create_directories(root);
    const auto write = [&](const char* name, std::string_view json, bool isGlb) {
      std::ofstream file(root / name, std::ios::binary);
      if (isGlb) {
        const uint32_t header[5] = { 0x46546C67, 2, static_cast<uint32_t>(sizeof(header) + json.size()), static_cast<uint32_t>(json.size()), 0x4E4F534A };
        file.write(reinterpret_cast<const char*>(header), sizeof(header));
      }
      file << json;
      return root / name;
    };
    // "meshes" という名前のノードがあっても、メッシュありにはしない
    constexpr std::string_view kModel     = R"({"asset":{"version":"2.0"},"meshes":[{"primitives":[]}]})";
    constexpr std::string_view kAnimation = R"({"asset":{"version":"2.0"},"nodes":[{"name":"meshes"}],"animations":[{}]})";

    [[maybe_unused]] const bool isModelGltf     = GltfHasMeshes(write("model.gltf", kModel, false));
    [[maybe_unused]] const bool isAnimationGltf = !GltfHasMeshes(write("animation.gltf", kAnimation, false));
    [[maybe_unused]] const bool isModelGlb      = GltfHasMeshes(write("model.glb", kModel, true));
    [[maybe_unused]] const bool isAnimationGlb  = !GltfHasMeshes(write("animation.glb", kAnimation, true));
    // 読めないファイルはモデルの扱い（今までどおり Model の一覧に出る）
    [[maybe_unused]] const bool isBrokenModel   = GltfHasMeshes(write("broken.gltf", "{", false)) && GltfHasMeshes(write("broken.glb", "glTF", false));
    assert(isModelGltf && isAnimationGltf && isModelGlb && isAnimationGlb && isBrokenModel);
    assert(IsModelFile("model.obj") && !IsAnimationOnlyFile("model.obj"));
    assert(IsModelFile(root / "model.glb") && IsAnimationOnlyFile(root / "animation.glb"));

    std::error_code ec;
    fs::remove_all(root, ec);
  }

  std::optional<std::string> ToAssetValue(std::string_view kindName, const std::filesystem::path& path) {
    const AssetKind* kind = FindAssetKind(kindName);
    if (!kind) {
      return std::nullopt;
    }
    const std::string      generic   = ToUtf8(path);
    const std::string_view extension = MatchExtension(*kind, generic);
    if (extension.empty()) {
      return std::nullopt;
    }
    // スクリプトはフォルダに関係なく、ファイル名と同じ名前の型
    if (kind->name == "Script") {
      const TypeInfo* type = FindScriptType(path);
      return type ? std::optional<std::string>(type->name) : std::nullopt;
    }
    for (const AssetRoot& root : kind->roots) {
      if (!generic.starts_with(root.dir)) {
        continue;
      }
      if (kind->accepts && !kind->accepts(path)) {
        return std::nullopt;
      }
      std::string value = root.keepDir ? generic : generic.substr(root.dir.size());
      if (!kind->keepExtension) {
        value.resize(value.size() - extension.size());
      }
      return value;
    }
    return std::nullopt;
  }

  std::filesystem::path ToAssetPath(std::string_view kindName, std::string_view value) {
    const AssetKind* kind = FindAssetKind(kindName);
    if (!kind || value.empty()) {
      return {};
    }
    std::error_code ec;
    if (kind->name == "Script") {
      const std::wstring fileName = StringUtility::ConvertString(std::string(value)) + L".h";
      for (const fs::directory_entry& item : fs::recursive_directory_iterator(kScriptRoot, ec)) {
        if (item.path().filename() == fileName) {
          return item.path();
        }
      }
      return {};
    }
    for (const AssetRoot& root : kind->roots) {
      if (root.keepDir) {
        if (value.starts_with(root.dir) && fs::exists(FromUtf8(std::string(value)), ec)) {
          return FromUtf8(std::string(value));
        }
        continue;
      }
      const std::string base = std::string(root.dir) + std::string(value);
      if (kind->keepExtension) {
        if (fs::exists(FromUtf8(base), ec)) {
          return FromUtf8(base);
        }
        continue;
      }
      for (std::string_view extension : kind->extensions) {
        if (const fs::path candidate = FromUtf8(base + std::string(extension)); fs::exists(candidate, ec)) {
          return candidate;
        }
      }
    }
    return {};
  }

  std::vector<std::string> ListAssets(std::string_view kindName) {
    std::vector<std::string> values;
    const AssetKind*         kind = FindAssetKind(kindName);
    if (!kind) {
      return values;
    }
    for (const AssetRoot& root : kind->roots) {
      std::error_code ec;
      for (fs::recursive_directory_iterator it(FromUtf8(std::string(root.dir)), ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) {
          // Actor の数だけファイルがあり、どの種類のアセットでもない
          if (IsSceneFolder(*it)) {
            it.disable_recursion_pending();
          }
          continue;
        }
        if (std::optional<std::string> value = ToAssetValue(kindName, it->path())) {
          values.push_back(std::move(*value));
        }
      }
    }
    // スクリプトは .h と .cpp が同じ値になる
    std::ranges::sort(values, LessIgnoreCase);
    const auto [first, last] = std::ranges::unique(values);
    values.erase(first, last);
    return values;
  }

  std::optional<std::string> AcceptAssetPayload(std::string_view kind) {
    // 先に種類を確かめ、違う種類では Accept を呼ばない（呼ぶとドロップ先が光る）
    const ImGuiPayload* dragging = ImGui::GetDragDropPayload();
    if (!dragging || !dragging->IsDataType(AssetBrowser::kAssetPayload)) {
      return std::nullopt;
    }
    std::optional<std::string> value = ToAssetValue(kind, FromUtf8(static_cast<const char*>(dragging->Data)));
    if (!value || !ImGui::AcceptDragDropPayload(AssetBrowser::kAssetPayload)) {
      return std::nullopt;
    }
    return value;
  }

  std::optional<std::string> AcceptAssetDrop(std::string_view kind) {
    if (!ImGui::BeginDragDropTarget()) {
      return std::nullopt;
    }
    std::optional<std::string> value = AcceptAssetPayload(kind);
    ImGui::EndDragDropTarget();
    return value;
  }

  void SetAssetOpener(std::string_view kind, std::function<void(const std::string& value)> opener) {
    AssetOpeners().insert_or_assign(std::string(kind), std::move(opener));
  }

  void OpenAsset(std::string_view kind, const std::string& value) {
    if (value.empty()) {
      return;
    }
    if (const auto it = AssetOpeners().find(kind); it != AssetOpeners().end()) {
      it->second(value);
      return;
    }
    const fs::path path = ToAssetPath(kind, value);
    if (path.empty()) {
      LogToConsole(std::format("{} not found: {}", kind, value), LogType::Warning);
      return;
    }
    if (IsSourceFile(path)) {
      OpenSourceFile(path);
    }
    else {
      OpenWithShell(path);
    }
  }

  bool MoveToRecycleBin(const std::vector<std::filesystem::path>& paths) {
    // pFrom は null 区切り・二重 null 終端のリスト
    std::wstring from;
    for (const fs::path& path : paths) {
      from += AbsolutePath(path).wstring();
      from.push_back(L'\0');
    }

    SHFILEOPSTRUCTW operation{};
    operation.wFunc  = FO_DELETE;
    operation.pFrom  = from.c_str();
    operation.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
    SHFileOperationW(&operation);

    // 一括操作は一部だけ成功し得るので、成否は実体の有無で判定する
    std::error_code ec;
    return std::ranges::none_of(paths, [&ec](const fs::path& path) { return fs::exists(path, ec); });
  }

  namespace {

    constexpr const char* kBakeFontPopup         = "Bake Font##AssetBrowser";
    constexpr const char* kCharacterSetDirectory = "resources/Fonts/CharSets";  // ゲームが足す字の一覧（UTF-8 の .txt）の置き場所

    /// <summary>
    /// 焼く字の一覧 1 つ。字は、選ばれて焼くときに作る
    /// </summary>
    struct CharacterSet {
      std::string                     label;
      std::function<std::u32string()> make;
      bool                            isSelected = false;
    };

    /// <summary>
    /// Bake Font のモーダルで選んでいる内容
    /// </summary>
    struct BakeFontRequest {
      fs::path                  source;
      fs::path                  output;
      bool                      allGlyphs = false;
      std::vector<CharacterSet> sets;
    };

    /// <summary>
    /// 別スレッドで進んでいる焼き込み
    /// </summary>
    struct BakeFontJob {
      fs::path                              source;
      fs::path                              output;
      std::string                           message;  ///< スレッドが書き、終わってから読む
      Font::BakeProgress                    progress;
      std::chrono::steady_clock::time_point startTime;
      std::future<bool>                     result;
    };

    std::optional<BakeFontRequest> pendingBakeFont;  ///< 次の DrawBakeFontPopup で開く
    BakeFontRequest                bakeFontRequest;  ///< 開いているモーダルの内容
    std::unique_ptr<BakeFontJob>   bakeFontJob;

    const fs::path& FontRootPath() {
      // kDirectory は末尾 "/" 付きのため、要素比較用に除く
      static const fs::path path = fs::path(Font::kDirectory).parent_path();
      return path;
    }

    std::u32string AsciiCharacters() {
      std::u32string characters;
      for (char32_t code = U' '; code <= U'~'; ++code) {
        characters.push_back(code);
      }
      return characters;
    }

    /// <summary>
    /// ImGui が持つ日本語の範囲（かな・全角の記号・常用漢字と人名用漢字）
    /// </summary>
    std::u32string JapaneseCharacters() {
      std::u32string characters;
      for (const ImWchar* range = ImGui::GetIO().Fonts->GetGlyphRangesJapanese(); range[0] != 0; range += 2) {
        for (char32_t code = range[0]; code <= range[1]; ++code) {
          characters.push_back(code);
        }
      }
      return characters;
    }

    /// <summary>
    /// JIS X 0208 の区（1〜94）の範囲にある字。Windows の Shift_JIS（コードページ 932）の表から引く
    /// </summary>
    std::u32string JisCharacters(int firstRow, int lastRow) {
      constexpr UINT kShiftJis  = 932;
      constexpr int  kCellCount = 94;

      std::u32string characters;
      for (int row = firstRow; row <= lastRow; ++row) {
        for (int cell = 1; cell <= kCellCount; ++cell) {
          // 区点 → Shift_JIS の 2 バイト
          const int  lead     = (row - 1) / 2 + (row <= 62 ? 0x81 : 0xC1);
          const int  trail    = row % 2 != 0 ? cell + (cell <= 63 ? 0x3F : 0x40) : cell + 0x9E;
          const char bytes[2] = { static_cast<char>(lead), static_cast<char>(trail) };
          wchar_t    wide[2]  = {};
          // 字が割り当てられていない点は失敗する
          if (MultiByteToWideChar(kShiftJis, MB_ERR_INVALID_CHARS, bytes, 2, wide, 2) == 1) {
            characters.push_back(wide[0]);
          }
        }
      }
      return characters;
    }

    std::u32string FileCharacters(const fs::path& path) {
      std::ifstream ifs(path, std::ios::binary);
      return StringUtility::ConvertToUtf32(std::string(std::istreambuf_iterator<char>(ifs), {}));
    }

    /// <summary>
    /// 元のフォントをファイル選択の窓で選ばせ、選ばれたら Bake Font のモーダルを開く
    /// </summary>
    /// <param name="directory">焼いたファイルを置くフォルダー</param>
    void RequestBakeFont(const fs::path& directory) {
      wchar_t       buffer[MAX_PATH]{};
      OPENFILENAMEW dialog{};
      dialog.lStructSize = sizeof(dialog);
      dialog.hwndOwner   = WinApp::GetInstance()->GetHWnd();
      dialog.lpstrTitle  = L"Bake Font";
      dialog.lpstrFilter = L"Font (*.ttf;*.otf)\0*.ttf;*.otf\0";
      dialog.lpstrFile   = buffer;
      dialog.nMaxFile    = MAX_PATH;
      // 作業ディレクトリが相対パスの基準なので、ダイアログに変えさせない
      dialog.Flags = OFN_NOCHANGEDIR | OFN_FILEMUSTEXIST;
      if (!GetOpenFileNameW(&dialog)) {
        return;
      }

      BakeFontRequest request;
      request.source = buffer;
      fs::path fileName = request.source.stem();
      fileName      += Font::kBakedExtension;
      request.output = directory / fileName;

      request.sets = {
        { "ASCII", AsciiCharacters, true },
        { "Japanese (kana, Joyo & Jinmeiyo kanji)", JapaneseCharacters, true },
        { "JIS non-kanji (kana & symbols)", [] { return JisCharacters(1, 8); } },
        { "JIS Level 1 kanji", [] { return JisCharacters(16, 47); } },
        { "JIS Level 2 kanji", [] { return JisCharacters(48, 84); } },
      };
      std::error_code error;
      for (const fs::directory_entry& entry : fs::directory_iterator(kCharacterSetDirectory, error)) {
        if (entry.is_regular_file(error) && HasExtension(entry.path(), { L".txt" })) {
          request.sets.push_back({ ToUtf8(entry.path().filename()), [path = entry.path()] { return FileCharacters(path); } });
        }
      }
      pendingBakeFont = std::move(request);
    }

    void StartBakeFont(const BakeFontRequest& request) {
      // 全部焼くときは、選んだ一覧を足さない（フォントに無い字として数えられるだけになる）
      std::u32string characters;
      if (!request.allGlyphs) {
        for (const CharacterSet& set : request.sets) {
          if (set.isSelected) {
            characters += set.make();
          }
        }
      }

      bakeFontJob            = std::make_unique<BakeFontJob>();
      bakeFontJob->source    = request.source;
      bakeFontJob->output    = request.output;
      bakeFontJob->startTime = std::chrono::steady_clock::now();
      bakeFontJob->result = std::async(std::launch::async, [job = bakeFontJob.get(), characters = std::move(characters), allGlyphs = request.allGlyphs] {
        return Font::Bake(job->source, characters, allGlyphs, job->output, job->message, &job->progress);
      });
    }

    void DrawBakeFontPopup() {
      if (pendingBakeFont) {
        bakeFontRequest = std::move(*pendingBakeFont);
        pendingBakeFont.reset();
        ImGui::OpenPopup(kBakeFontPopup);
      }
      if (!ImGui::BeginPopupModal(kBakeFontPopup, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        return;
      }
      BakeFontRequest& request = bakeFontRequest;

      ImGui::TextUnformatted(ToUtf8(request.source.filename()).c_str());
      ImGui::TextDisabled("Output: %s", ToUtf8(request.output).c_str());
      std::error_code error;
      if (fs::exists(request.output, error)) {
        ImGui::TextColored(GetEditorColors().warning, "This file exists and will be replaced.");
      }

      ImGui::SeparatorText("Characters");
      ImGui::Checkbox("All characters in the font", &request.allGlyphs);
      ImGui::SetItemTooltip("For a font with few characters. A Japanese font has more than 10,000, which makes a very large file.");
      ImGui::BeginDisabled(request.allGlyphs);
      for (CharacterSet& set : request.sets) {
        ImGui::Checkbox(set.label.c_str(), &set.isSelected);
      }
      ImGui::EndDisabled();
      ImGui::TextDisabled("Characters the font does not have are skipped.");
      ImGui::TextDisabled("Put UTF-8 .txt files in %s/ to add your own sets.", kCharacterSetDirectory);

      ImGui::BeginDisabled(!request.allGlyphs && std::ranges::none_of(request.sets, &CharacterSet::isSelected));
      const bool bake = ImGui::Button(ICON_FA_FONT "  Bake");
      ImGui::EndDisabled();
      ImGui::SameLine();
      const bool cancel = ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape);
      if (bake) {
        StartBakeFont(request);
      }
      if (bake || cancel) {
        ImGui::CloseCurrentPopup();
      }
      ImGui::EndPopup();
    }

  } // namespace

  void DrawBakeFontProgress() {
    if (!bakeFontJob) {
      return;
    }
    BakeFontJob& job = *bakeFontJob;
    if (job.result.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
      const std::chrono::duration<float> elapsed = std::chrono::steady_clock::now() - job.startTime;
      const std::string                  step    = std::format("{} {} / {}", job.progress.step.load(), job.progress.done.load(), job.progress.total.load());
      UI::ProgressToast("##BakeFontProgress", ICON_FA_FONT "  Baking font", elapsed.count(), step.c_str());
      return;
    }

    const std::string name = ToUtf8(job.output.filename());
    if (job.result.get()) {
      LogToConsole(std::format("Baked {}: {}", name, job.message), LogType::Info);

      // Release のビルドは resources を丸ごと出力へ写すので、元のフォントがその中にあると一緒に配られる
      std::error_code error;
      const fs::path  relative = fs::relative(job.source, kGameRoot, error);
      if (!error && !relative.empty() && *relative.begin() != "..") {
        LogToConsole(std::format("{} is inside {}/, so a Release build copies it into the game. Keep the source font outside the project if it must not ship",
                                 ToUtf8(job.source.filename()), kGameRoot),
                     LogType::Warning);
      }
      const std::optional<std::string> key = ToAssetValue("Font", job.output);
      if (key && Font::IsCached(*key)) {
        LogToConsole(std::format("{} was already loaded. Restart the editor to see the new one", name), LogType::Warning);
      }
    }
    else {
      LogToConsole(std::format("Could not bake {}: {}", name, job.message), LogType::Error);
    }
    bakeFontJob.reset();
  }

  AssetBrowser::~AssetBrowser() {
    CloseWatches();

    // 焼いている途中なら、やめさせて終わるのを待つ（スレッドを残したままプロセスを終わらせない）
    if (bakeFontJob) {
      bakeFontJob->progress.isCanceled = true;
      bakeFontJob.reset();
    }
  }

  void AssetBrowser::Initialize(bool* isOpen) {
    isOpen_ = isOpen;

    // ini に保存が無い場合の既定値（ini は最初の NewFrame で読まれて上書きされる）
    savedState.thumbnailSize = thumbnailSize_;

    ImGuiSettingsHandler handler;
    handler.TypeName   = "AssetBrowser";
    handler.TypeHash   = ImHashStr(handler.TypeName);
    handler.ReadOpenFn = SettingsReadOpen;
    handler.ReadLineFn = SettingsReadLine;
    handler.WriteAllFn = SettingsWriteAll;
    ImGui::AddSettingsHandler(&handler);

    DragAcceptFiles(WinApp::GetInstance()->GetHWnd(), TRUE);
  }

  std::span<const ShortcutBinding<AssetBrowser>> AssetBrowser::Shortcuts() {
    // 確認の有無は RequestDelete が Shift で決める
    constexpr auto deleteSelection = [](AssetBrowser& browser) {
      if (std::vector<fs::path> targets = browser.SelectedPaths(); !targets.empty()) {
        browser.RequestDelete(std::move(targets));
      }
    };
    // 修飾キーまで一致した組み合わせだけが反応するので、Shift 併用は別の行にする
    static constexpr ShortcutBinding<AssetBrowser> kShortcuts[] = {
      { ImGuiKey_Delete,                  ImGuiInputFlags_None, "Move to the Recycle Bin (asks first)",   deleteSelection },
      { ImGuiMod_Shift | ImGuiKey_Delete, ImGuiInputFlags_None, "Move to the Recycle Bin without asking", deleteSelection },
      { .description = "Open a folder, or open a file with its default app", .keyLabel = "Double-click" },
    };
    return kShortcuts;
  }

  void AssetBrowser::Draw() {
    // ドロップ先の判定には直近フレームのウィンドウ矩形を使う（閉じていれば空なので何も取り込まない）
    const WinApp::DroppedFiles& dropped = WinApp::GetInstance()->GetDroppedFiles();
    if (!dropped.paths.empty() && ImRect(windowMin_, windowMax_).Contains(ImVec2(dropped.position.x, dropped.position.y))) {
      ImportFiles(dropped.paths);
    }
    windowMin_ = windowMax_ = ImVec2();

    if (!*isOpen_) {
      return;
    }

    // 閉じている間に溜まった通知もここで拾う
    for (void* handle : watchHandles_) {
      if (WaitForSingleObject(handle, 0) == WAIT_OBJECT_0) {
        needsRefresh_ = true;
      }
    }
    if (needsRefresh_) {
      Refresh();
    }
    if (!pendingDir_.empty()) {
      SetCurrentDir(std::move(pendingDir_));
      pendingDir_.clear();
      ScanEntries();
    }

    if (ImGui::Begin(WindowTitle::kAssets, isOpen_)) {
      windowMin_ = ImGui::GetWindowPos();
      windowMax_ = ImVec2(windowMin_.x + ImGui::GetWindowWidth(), windowMin_.y + ImGui::GetWindowHeight());

      DrawToolbar();

      ImGui::BeginChild("##Tree", ImVec2(kTreeInitialWidth, 0.0f), ImGuiChildFlags_Borders | ImGuiChildFlags_ResizeX);
      for (const Folder& root : roots_) {
        ImGui::SetNextItemOpen(true, ImGuiCond_FirstUseEver);
        DrawFolderTree(root);
      }
      revealInTree_ = false;
      ImGui::EndChild();

      ImGui::SameLine();

      ImGui::BeginGroup();
      // 下段の Size スライダー分の高さを残す
      const float footerHeight = ImGui::GetFrameHeightWithSpacing();
      ImGui::BeginChild("##Grid", ImVec2(0.0f, -footerHeight));
      DrawGrid();
      DrawBackgroundContextMenu();
      ImGui::EndChild();
      ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10.0f);
      if (ImGui::SliderFloat("##Size", &thumbnailSize_, kMinThumbnailSize, kMaxThumbnailSize, "Size %.0f")) {
        savedState.thumbnailSize = thumbnailSize_;
        ImGui::MarkIniSettingsDirty();
      }
      ImGui::EndGroup();

      DrawPopups();
    }
    ImGui::End();
  }

  AssetBrowser::Folder AssetBrowser::BuildFolder(const std::filesystem::path& path) {
    Folder folder{ path, ToUtf8(path.filename()), {} };

    std::error_code ec;
    for (const fs::directory_entry& item : fs::directory_iterator(path, ec)) {
      if (item.is_directory(ec) && !IsSceneFolder(item)) {
        folder.children.push_back(BuildFolder(item.path()));
      }
    }
    std::ranges::sort(folder.children, LessIgnoreCase, &Folder::name);
    return folder;
  }

  void AssetBrowser::Refresh() {
    needsRefresh_ = false;

    CloseWatches();
    roots_.clear();
    std::error_code ec;
    for (const fs::path& root : { fs::path(kGameRoot), fs::path(kScriptRoot), EngineRootPath() }) {
      if (!fs::is_directory(root, ec)) {
        continue;
      }
      roots_.push_back(BuildFolder(root));

      // 追加・削除・リネームのみ監視する（内容の更新はサムネイルのホットリロード扱いで対象外）
      const HANDLE handle = FindFirstChangeNotificationW(root.c_str(), TRUE, FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME);
      if (handle != INVALID_HANDLE_VALUE) {
        watchHandles_.push_back(handle);
      }
    }

    // 初回は imgui.ini の値を復元する（ini は最初の NewFrame で読まれ、最初の Draw より前）
    fs::path dir = currentDir_;
    if (dir.empty()) {
      dir            = FromUtf8(savedState.currentDir);
      thumbnailSize_ = savedState.thumbnailSize;
    }
    while (!dir.empty() && !fs::is_directory(dir, ec)) {
      dir = dir.parent_path();
    }
    if (dir.empty() && !roots_.empty()) {
      dir = roots_.front().path;
    }
    if (dir != currentDir_) {
      SetCurrentDir(std::move(dir));
    }
    ScanEntries();
  }

  void AssetBrowser::ScanEntries() {
    // 再走査をまたいで選択を保つ（フォルダが変われば一致するパスが無く、全て解除される）
    std::vector<fs::path> selected = SelectedPaths();
    std::ranges::sort(selected);
    entries_.clear();

    std::error_code ec;
    for (const fs::directory_entry& item : fs::directory_iterator(currentDir_, ec)) {
      if (IsSceneFolder(item)) {
        continue;
      }
      const bool isDirectory = item.is_directory(ec);
      const bool isSelected  = std::ranges::binary_search(selected, item.path());
      entries_.push_back({ item.path(), ToUtf8(item.path().filename()), isDirectory ? std::string() : ToAssetValue("Texture", item.path()).value_or(std::string()),
        isDirectory ? ICON_FA_FOLDER : FileIcon(item.path()), isDirectory, isSelected });
    }
    std::ranges::sort(entries_, [](const Entry& a, const Entry& b) {
      if (a.isDirectory != b.isDirectory) {
        return a.isDirectory;
      }
      return LessIgnoreCase(a.name, b.name);
    });
  }

  void AssetBrowser::CloseWatches() {
    for (void* handle : watchHandles_) {
      FindCloseChangeNotification(handle);
    }
    watchHandles_.clear();
  }

  void AssetBrowser::SetCurrentDir(std::filesystem::path dir) {
    currentDir_   = std::move(dir);
    revealInTree_ = true;

    savedState.currentDir = ToUtf8(currentDir_);
    ImGui::MarkIniSettingsDirty();
  }

  void AssetBrowser::ImportFiles(const std::vector<std::filesystem::path>& sources) {
    if (IsEngineCopy(currentDir_)) {
      LogToConsole(kReadOnlyWarning, LogType::Warning);
      return;
    }

    std::error_code ec;
    const fs::path  destinationDir = fs::weakly_canonical(currentDir_, ec);
    for (const fs::path& source : sources) {
      // フォルダを自身の配下へコピーすると再帰が終わらない
      if (IsSameOrAncestor(fs::weakly_canonical(source, ec), destinationDir)) {
        LogToConsole(std::format("Assets: Cannot copy {} into itself", ToUtf8(source)), LogType::Warning);
        continue;
      }

      const fs::path destination = MakeUniquePath(currentDir_ / source.filename());
      fs::copy(source, destination, fs::copy_options::recursive, ec);
      if (ec) {
        LogToConsole(std::format("Assets: Failed to import {} (error {})", ToUtf8(source), ec.value()), LogType::Error);
      }
      else {
        LogToConsole(std::format("Assets: Imported {}", ToUtf8(destination)));
      }
    }
    needsRefresh_ = true;
  }

  void AssetBrowser::DrawToolbar() {
    if (UI::IconButton(ICON_FA_ROTATE, "Refresh")) {
      needsRefresh_ = true;
    }

    // パンくずは枠の無いボタンにする（ホバーしたときだけ背景が出る）
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    fs::path partial;
    int      depth = 0;
    for (const fs::path& part : currentDir_) {
      partial /= part;
      ImGui::SameLine();
      if (depth > 0) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled(ICON_FA_CHEVRON_RIGHT);
        ImGui::SameLine();
      }
      ImGui::PushID(depth++);
      if (ImGui::Button(ToUtf8(part).c_str())) {
        pendingDir_ = partial;
      }
      ImGui::PopID();
    }
    ImGui::PopStyleColor();

    // 検索欄を右端に寄せる
    ImGui::SameLine();
    const float filterWidth = ImGui::GetFontSize() * 14.0f;
    UI::AlignRight(filterWidth);
    ImGui::SetNextItemWidth(filterWidth);
    if (ImGui::InputTextWithHint("##Filter", ICON_FA_MAGNIFYING_GLASS "  Search", filter_.InputBuf, IM_ARRAYSIZE(filter_.InputBuf))) {
      filter_.Build();
      // 検索で隠れた項目が選択に残ると、見えないまま削除対象に入る
      for (Entry& entry : entries_) {
        entry.isSelected = entry.isSelected && filter_.PassFilter(entry.name.c_str());
      }
    }
    ImGui::SetItemTooltip("Search (\"a,b\" = OR, \"-a\" = exclude)");
  }

  void AssetBrowser::DrawFolderTree(const Folder& folder) {
    const bool isCurrent = folder.path == currentDir_;

    ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_OpenOnDoubleClick | ImGuiTreeNodeFlags_SpanAvailWidth;
    if (folder.children.empty()) {
      flags |= ImGuiTreeNodeFlags_Leaf;
    }
    if (isCurrent) {
      flags |= ImGuiTreeNodeFlags_Selected;
    }

    // グリッドやパンくずで移動したとき、表示中フォルダの祖先を開いて見える位置へスクロールする
    if (revealInTree_ && !isCurrent && IsSameOrAncestor(folder.path, currentDir_)) {
      ImGui::SetNextItemOpen(true);
    }
    const bool isNodeOpen = ImGui::TreeNodeEx(folder.name.c_str(), flags, ICON_FA_FOLDER "  %s", folder.name.c_str());
    if (revealInTree_ && isCurrent && !ImGui::IsItemVisible()) {
      ImGui::SetScrollHereY();
    }

    if (ImGui::IsItemClicked() && !ImGui::IsItemToggledOpen()) {
      pendingDir_ = folder.path;
    }
    DrawItemContextMenu(folder.path, true, {}, false);

    if (isNodeOpen) {
      for (const Folder& child : folder.children) {
        DrawFolderTree(child);
      }
      ImGui::TreePop();
    }
  }

  void AssetBrowser::DrawGrid() {
    if (entries_.empty()) {
      ImGui::TextDisabled("(empty)");
      return;
    }

    const float spacing = ImGui::GetStyle().ItemSpacing.x;
    const int   columns = (std::max)(1, static_cast<int>((ImGui::GetContentRegionAvail().x + spacing) / (thumbnailSize_ + spacing)));

    // ponytail: 範囲選択の起点は ImGui が添字で覚えるため、再走査後は同じ位置の別項目が起点になる。気になるなら再走査時に起点を捨てる
    const int itemCount = static_cast<int>(entries_.size());
    ApplySelectionRequests(ImGui::BeginMultiSelect(ImGuiMultiSelectFlags_ClearOnEscape | ImGuiMultiSelectFlags_ClearOnClickVoid, -1, itemCount));

    int loadBudget = kMaxThumbnailLoadsPerFrame;
    int column     = 0;
    for (int i = 0; i < itemCount; ++i) {
      const Entry& entry = entries_[i];
      if (!filter_.PassFilter(entry.name.c_str())) {
        continue;
      }
      if (column > 0) {
        ImGui::SameLine();
      }
      // 位置でなく名前を ID にする（再走査で並びが変わっても、開いているメニューが別のファイルへ付け替わらない）
      ImGui::PushID(entry.name.c_str());
      ImGui::SetNextItemSelectionUserData(i);
      DrawItem(entry, loadBudget);
      ImGui::PopID();
      column = (column + 1) % columns;
    }

    ProcessShortcuts(Shortcuts(), *this);

    ApplySelectionRequests(ImGui::EndMultiSelect());
  }

  void AssetBrowser::ApplySelectionRequests(const ImGuiMultiSelectIO* io) {
    const int lastIndex = static_cast<int>(entries_.size()) - 1;
    for (const ImGuiSelectionRequest& request : io->Requests) {
      // SetAll は範囲を持たないので全件に読み替える
      const bool isSetAll = request.Type == ImGuiSelectionRequestType_SetAll;
      // ImGui が覚えている起点の添字は項目数が減った後も残り得るので、範囲内へ収める
      const int first = isSetAll ? 0 : (std::max)(0, static_cast<int>(request.RangeFirstItem));
      const int last  = isSetAll ? lastIndex : (std::min)(lastIndex, static_cast<int>(request.RangeLastItem));
      for (int i = first; i <= last; ++i) {
        // 検索で隠れている項目は選択させない（見えないまま削除対象に入るのを防ぐ）
        entries_[i].isSelected = request.Selected && filter_.PassFilter(entries_[i].name.c_str());
      }
    }
  }

  std::vector<std::filesystem::path> AssetBrowser::SelectedPaths() const {
    std::vector<fs::path> paths;
    for (const Entry& entry : entries_) {
      if (entry.isSelected) {
        paths.push_back(entry.path);
      }
    }
    return paths;
  }

  void AssetBrowser::DrawItem(const Entry& entry, int& loadBudget) {
    const ImVec2 pos         = ImGui::GetCursorScreenPos();
    const float  labelHeight = ImGui::GetTextLineHeightWithSpacing();

    if (ImGui::Selectable("##Item", entry.isSelected, ImGuiSelectableFlags_AllowDoubleClick, ImVec2(thumbnailSize_, thumbnailSize_ + labelHeight))) {
      if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
        if (entry.isDirectory) {
          pendingDir_ = entry.path;
        }
        else if (!OpenInRegisteredEditor(entry.path)) {
          if (IsSourceFile(entry.path)) {
            OpenSourceFile(entry.path);
          }
          else {
            OpenWithShell(entry.path);
          }
        }
      }
    }
    // ファイルはどれもドラッグでき、受け取る側が種類を見て選ぶ。ツールチップ（ウィンドウ）の End で直前のアイテムは Selectable に戻る
    if (!entry.isDirectory && ImGui::BeginDragDropSource()) {
      const std::string path = ToUtf8(entry.path);
      ImGui::SetDragDropPayload(kAssetPayload, path.c_str(), path.size() + 1);
      ImGui::TextUnformatted(entry.name.c_str());
      ImGui::EndDragDropSource();
    }

    // ポップアップの End で直前のアイテムは Selectable に戻るので、以降の判定はそのまま使える
    DrawItemContextMenu(entry.path, entry.isDirectory, entry.textureKey, entry.isSelected);

    // スクロール外の項目は読み込みも描画もしない
    if (!ImGui::IsItemVisible()) {
      return;
    }

    TextureManager*             textureManager = TextureManager::GetInstance();
    const DirectX::TexMetadata* metadata       = nullptr;
    if (!entry.textureKey.empty()) {
      if (!textureManager->IsLoaded(entry.textureKey) && loadBudget > 0) {
        textureManager->LoadTexture(entry.textureKey);
        --loadBudget;
      }
      if (textureManager->IsLoaded(entry.textureKey)) {
        // ImGui のシェーダーは Texture2D 前提のため cubemap などはアイコン表示にする
        const DirectX::TexMetadata& candidate = textureManager->GetMetaData(entry.textureKey);
        if (candidate.dimension == DirectX::TEX_DIMENSION_TEXTURE2D && !candidate.IsCubemap()) {
          metadata = &candidate;
        }
      }
    }

    if (ImGui::BeginItemTooltip()) {
      ImGui::TextUnformatted(ToUtf8(entry.path).c_str());
      if (metadata) {
        ImGui::TextDisabled("%zu x %zu", metadata->width, metadata->height);
      }
      ImGui::EndTooltip();
    }

    ImDrawList*  drawList = ImGui::GetWindowDrawList();
    const float  padding  = thumbnailSize_ * kIconPaddingRatio;
    const ImVec2 iconMin(pos.x + padding, pos.y + padding);
    const ImVec2 iconMax(pos.x + thumbnailSize_ - padding, pos.y + thumbnailSize_ - padding);
    if (metadata) {
      const ImTextureID texture = static_cast<ImTextureID>(textureManager->GetSRVGPUHandle(entry.textureKey).ptr);
      DrawFitImage(drawList, texture, static_cast<float>(metadata->width), static_cast<float>(metadata->height), iconMin, iconMax);
    }
    else {
      DrawLargeIcon(drawList, entry.icon, entry.isDirectory ? kFolderColor : ImGui::GetColorU32(ImGuiCol_Text, 0.75f), iconMin, iconMax);
    }

    // 収まる名前は中央寄せ、はみ出す名前は末尾を "..." で省略
    const ImVec2 textSize  = ImGui::CalcTextSize(entry.name.c_str());
    const float  labelMaxX = pos.x + thumbnailSize_;
    const ImVec2 labelMin(pos.x + (std::max)(0.0f, (thumbnailSize_ - textSize.x) * 0.5f), pos.y + thumbnailSize_);
    const ImVec2 labelMax(labelMaxX, labelMin.y + labelHeight);
    ImGui::RenderTextEllipsis(drawList, labelMin, labelMax, labelMaxX, labelMaxX, entry.name.c_str(), nullptr, &textSize);
  }

  void AssetBrowser::DrawItemContextMenu(const std::filesystem::path& path, bool isDirectory, const std::string& textureKey, bool isSelected) {
    if (!ImGui::BeginPopupContextItem()) {
      return;
    }

    if (ImGui::MenuItem(ICON_FA_ARROW_UP_RIGHT_FROM_SQUARE "  Open")) {
      if (isDirectory) {
        pendingDir_ = path;
      }
      else if (IsSourceFile(path)) {
        OpenSourceFile(path);
      }
      else {
        OpenWithShell(path);
      }
    }
    if (ImGui::MenuItem(ICON_FA_FOLDER_OPEN "  Show in Explorer")) {
      ShowInExplorer(path);
    }

    ImGui::Separator();
    if (ImGui::MenuItem(ICON_FA_COPY "  Copy Path")) {
      ImGui::SetClipboardText(ToUtf8(path).c_str());
    }
    if (!textureKey.empty() && ImGui::MenuItem(ICON_FA_KEY "  Copy Texture Key")) {
      ImGui::SetClipboardText(textureKey.c_str());
    }

    ImGui::Separator();
    const bool isEngineCopy = IsEngineCopy(path);
    if (!textureKey.empty()) {
      TextureManager* textureManager = TextureManager::GetInstance();
      bool            isColor        = textureManager->IsColorTexture(textureKey);
      if (ImGui::MenuItem(ICON_FA_PALETTE "  Color (sRGB)", nullptr, &isColor, !isEngineCopy)) {
        textureManager->SetColorTexture(textureKey, isColor);
      }
      ImGui::SetItemTooltip("Turn off for non-color data such as noise and masks");
    }
    // ルート（親を持たない）は名前変更・削除させない
    const bool canModify = !isEngineCopy && path.has_parent_path();
    if (isDirectory && ImGui::MenuItem(ICON_FA_FOLDER_PLUS "  New Folder", nullptr, false, !isEngineCopy)) {
      CreateFolder(path);
    }
    if (ImGui::MenuItem(ICON_FA_PEN "  Rename", nullptr, false, canModify)) {
      RequestRename(path);
    }
    // 選択中の項目から開いたメニューは、選択全体を削除対象にする
    std::vector<fs::path> targets     = isSelected ? SelectedPaths() : std::vector<fs::path>{ path };
    const std::string     deleteLabel = targets.size() > 1 ? std::format(ICON_FA_TRASH_CAN "  Delete {} items###Delete", targets.size()) : ICON_FA_TRASH_CAN "  Delete###Delete";
    if (ImGui::MenuItem(deleteLabel.c_str(), nullptr, false, canModify)) {
      RequestDelete(std::move(targets));
    }
    if (isEngineCopy) {
      ImGui::TextDisabled("EngineResources is read-only (build-time copy)");
    }

    ImGui::EndPopup();
  }

  void AssetBrowser::DrawBackgroundContextMenu() {
    if (!ImGui::BeginPopupContextWindow("##GridContext", ImGuiPopupFlags_MouseButtonRight | ImGuiPopupFlags_NoOpenOverItems)) {
      return;
    }

    if (ImGui::MenuItem(ICON_FA_FOLDER_PLUS "  New Folder", nullptr, false, !IsEngineCopy(currentDir_))) {
      CreateFolder(currentDir_);
    }
    if (IsSameOrAncestor(kScriptRoot, currentDir_) && ImGui::MenuItem(ICON_FA_FILE_CIRCLE_PLUS "  New Script...")) {
      RequestNewScriptPopup(currentDir_.generic_string());
    }
    if (IsSameOrAncestor(FontRootPath(), currentDir_) && ImGui::MenuItem(ICON_FA_FONT "  Bake Font...", nullptr, false, !bakeFontJob)) {
      RequestBakeFont(currentDir_);
    }
    if (ImGui::MenuItem(ICON_FA_FOLDER_OPEN "  Show in Explorer")) {
      OpenWithShell(currentDir_);
    }
    if (ImGui::MenuItem(ICON_FA_COPY "  Copy Path")) {
      ImGui::SetClipboardText(ToUtf8(currentDir_).c_str());
    }
    ImGui::Separator();
    if (ImGui::MenuItem(ICON_FA_ROTATE "  Refresh")) {
      needsRefresh_ = true;
    }

    ImGui::EndPopup();
  }

  void AssetBrowser::DrawPopups() {
    if (openRenamePopup_) {
      ImGui::OpenPopup(kRenamePopup);
      openRenamePopup_ = false;
    }
    if (openDeletePopup_) {
      ImGui::OpenPopup(kDeletePopup);
      openDeletePopup_ = false;
    }

    if (ImGui::BeginPopupModal(kRenamePopup, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
      if (ImGui::IsWindowAppearing()) {
        ImGui::SetKeyboardFocusHere();
      }
      const bool entered = ImGui::InputText("##Name", renameBuffer_, sizeof(renameBuffer_), ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
      const bool ok      = ImGui::Button("OK");
      ImGui::SameLine();
      const bool cancel = ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape);
      if (entered || ok) {
        ApplyRename();
      }
      if (entered || ok || cancel) {
        ImGui::CloseCurrentPopup();
      }
      ImGui::EndPopup();
    }

    if (ImGui::BeginPopupModal(kDeletePopup, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
      ImGui::Text("Move %zu item(s) to Recycle Bin?", deleteTargets_.size());
      for (size_t i = 0; i < (std::min)(deleteTargets_.size(), kMaxDeleteListLines); ++i) {
        ImGui::TextDisabled("%s", ToUtf8(deleteTargets_[i]).c_str());
      }
      if (deleteTargets_.size() > kMaxDeleteListLines) {
        ImGui::TextDisabled("... and %zu more", deleteTargets_.size() - kMaxDeleteListLines);
      }
      if (ImGui::Button(ICON_FA_TRASH_CAN "  Delete")) {
        ApplyDelete();
        ImGui::CloseCurrentPopup();
      }
      ImGui::SameLine();
      if (ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
        ImGui::CloseCurrentPopup();
      }
      ImGui::EndPopup();
    }

    DrawBakeFontPopup();
  }

  void AssetBrowser::RequestRename(const std::filesystem::path& path) {
    renameTarget_ = path;
    strncpy_s(renameBuffer_, ToUtf8(path.filename()).c_str(), _TRUNCATE);
    openRenamePopup_ = true;
  }

  void AssetBrowser::ApplyRename() {
    const std::string newName = renameBuffer_;
    if (newName.empty() || newName.find_first_of("/\\") != std::string::npos) {
      LogToConsole(std::format("Assets: Invalid name \"{}\"", newName), LogType::Warning);
      return;
    }

    const fs::path  destination = renameTarget_.parent_path() / FromUtf8(newName);
    std::error_code ec;
    // 大文字小文字だけの変更は同じ実体を指すので許可する
    if (fs::exists(destination, ec) && !fs::equivalent(renameTarget_, destination, ec)) {
      LogToConsole(std::format("Assets: {} already exists", ToUtf8(destination)), LogType::Warning);
      return;
    }
    // シーンは、Actor のファイルのフォルダーも同じ名前に変える
    const fs::path sceneFolder    = SceneFolderOf(renameTarget_);
    const fs::path newSceneFolder = SceneFolderOf(destination);
    const bool     movesFolder    = !sceneFolder.empty() && fs::is_directory(sceneFolder, ec);
    if (movesFolder && (newSceneFolder.empty() || (fs::exists(newSceneFolder, ec) && !fs::equivalent(sceneFolder, newSceneFolder, ec)))) {
      LogToConsole(std::format("Assets: Cannot rename the scene to \"{}\" (keep the .scene.json extension, and use a name whose folder does not exist)", newName), LogType::Warning);
      return;
    }
    fs::rename(renameTarget_, destination, ec);
    if (ec) {
      LogToConsole(std::format("Assets: Failed to rename {} (error {})", ToUtf8(renameTarget_), ec.value()), LogType::Error);
      return;
    }
    if (movesFolder) {
      fs::rename(sceneFolder, newSceneFolder, ec);
      if (ec) {
        // ファイルだけ名前が変わると、中身の無いシーンとして開いてしまう
        LogToConsole(std::format("Assets: Failed to rename {} (error {})", ToUtf8(sceneFolder), ec.value()), LogType::Error);
        fs::rename(destination, renameTarget_, ec);
        return;
      }
    }

    // 次の ScanEntries は選択をパスで引き継ぐので、名前が変わった分を先に付け替えておく
    for (Entry& entry : entries_) {
      if (IsSameOrAncestor(renameTarget_, entry.path)) {
        entry.path = Rebase(entry.path, renameTarget_, destination);
      }
    }
    if (IsSameOrAncestor(renameTarget_, currentDir_)) {
      SetCurrentDir(Rebase(currentDir_, renameTarget_, destination));
    }
    needsRefresh_ = true;
  }

  void AssetBrowser::RequestDelete(std::vector<std::filesystem::path> targets) {
    // メニューの Delete は無効表示で防げるが、Delete キーには無効表示が無い
    if (std::ranges::any_of(targets, IsEngineCopy)) {
      LogToConsole(kReadOnlyWarning, LogType::Warning);
      return;
    }

    deleteTargets_ = std::move(targets);
    if (ImGui::GetIO().KeyShift) {
      ApplyDelete();
    }
    else {
      openDeletePopup_ = true;
    }
  }

  void AssetBrowser::ApplyDelete() {
    // シーンは、Actor のファイルのフォルダーも一緒に消す（確認の画面とログには、選んだファイルだけを出す）
    std::vector<fs::path> paths = deleteTargets_;
    for (const fs::path& target : deleteTargets_) {
      std::error_code ec;
      if (const fs::path sceneFolder = SceneFolderOf(target); !sceneFolder.empty() && fs::is_directory(sceneFolder, ec)) {
        paths.push_back(sceneFolder);
      }
    }
    MoveToRecycleBin(paths);

    // 一括操作は一部だけ成功し得るので、成否は対象ごとに実体の有無で判定する
    std::error_code ec;
    for (const fs::path& target : deleteTargets_) {
      if (fs::exists(target, ec)) {
        LogToConsole(std::format("Assets: Failed to delete {}", ToUtf8(target)), LogType::Error);
      }
      else {
        LogToConsole(std::format("Assets: Moved {} to Recycle Bin", ToUtf8(target)));
      }
    }
    needsRefresh_ = true;
  }

  void AssetBrowser::CreateFolder(const std::filesystem::path& parent) {
    const fs::path  folder = MakeUniquePath(parent / "New Folder");
    std::error_code ec;
    if (!fs::create_directory(folder, ec)) {
      LogToConsole(std::format("Assets: Failed to create {} (error {})", ToUtf8(folder), ec.value()), LogType::Error);
      return;
    }
    needsRefresh_ = true;
    RequestRename(folder);
  }

} // namespace Tako
