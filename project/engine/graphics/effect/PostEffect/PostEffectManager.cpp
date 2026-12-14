#include "PostEffectManager.h"
#include "Camera.h"
#include "DX12Basic.h"
#include "EaseFunc.h"
#include "FrameTimer.h"
#include "Logger.h"
#include "Mat4x4Func.h"
#include "MaterialLibrary.h"
#include "MaterialPropertyBlock.h"
#include "TextureManager.h"
#ifdef TAKO_EDITOR
#include "EditorUI.h"
#include "AssetBrowser.h"
#include "DebugUIManager.h"
#include "ImGuiManager.h"
#include "OverrideField.h"
#endif

#include <json.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>

namespace Tako {

  using json = nlohmann::json;

  // プロファイル保存用。ADL で見つかるよう型と同じ名前空間に置き、static で他翻訳単位と衝突させない
  static void to_json(json& j, const Vector2& v) { j = { v.x, v.y }; }
  static void from_json(const json& j, Vector2& v) { v = { j.at(0).get<float>(), j.at(1).get<float>() }; }
  static void to_json(json& j, const Vector3& v) { j = { v.x, v.y, v.z }; }
  static void from_json(const json& j, Vector3& v) { v = { j.at(0).get<float>(), j.at(1).get<float>(), j.at(2).get<float>() }; }
  static void to_json(json& j, const Color& c) { j = { c.r, c.g, c.b, c.a }; }
  static void from_json(const json& j, Color& c) { c = { j.at(0).get<float>(), j.at(1).get<float>(), j.at(2).get<float>(), j.at(3).get<float>() }; }

  // 実行時に決まる値（投影逆行列・画面サイズ・時間・ブラー方向）と padding は保存しない
  NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(VignetteParam, power, range, color)
  NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(BloomParam, intensity, threshold, scatter, tint)
  NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(RadialBlurParam, center, blurWidth, sampleCount)
  NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(RGBSplitParam, redOffset, greenOffset, blueOffset, intensity)
  NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(BWFilterParam, threshold)
  NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(LuminanceOutlineParam, outlineThickness)
  NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(DepthOutlineParam, outlineThickness)
  NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(FogParam, color, density)
  NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(DissolveParam, threshold, edgeThickness, edgeColor)
  NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(GaussianBlurParam, sigma, kernelSize)

  namespace {

    const std::filesystem::path kProfileDirectory = "resources/Json/PostEffects";

    std::filesystem::path ProfilePath(const std::string& name) {
      return kProfileDirectory / (name + ".json");
    }

    // to_json が定義された（保存対象の）型だけ扱う。PropertyBlock はインスタンスの上書きだけを保存するので含めない
    template<class T>
    concept SerializableParam = requires(json& j, const T& param) { to_json(j, param); };

    /// <summary>
    /// .shader.json のエフェクト（値を PropertyBlock で持つ定義）の既定値。型付きのエフェクトや未登録なら nullptr
    /// </summary>
    const PropertyBlock* FindDefaults(std::string_view name)
    {
      const PostEffectDefinition* definition = FindPostEffect(name);
      return definition ? std::get_if<PropertyBlock>(&definition->defaultParam) : nullptr;
    }

    /// <summary>
    /// overrides にある値だけを JSON にする（解決済みの param は次の Resolve まで古いので、保存と EditTracker の比較には使わない）
    /// </summary>
    json SerializeOverrides(const MaterialPropertyLayout& layout, const MaterialPropertyBlock& overrides)
    {
      std::vector<uint8_t> bytes(layout.constantSize);
      overrides.Apply(layout, bytes);
      json values = layout.SerializeValues(bytes);
      for (auto it = values.begin(); it != values.end();) {
        it = overrides.Has(it.key()) ? std::next(it) : values.erase(it);
      }
      return values;
    }

    /// <summary>
    /// input を direction の向きにぼかして output へ書く
    /// </summary>
    void BlurPass(const PostEffectFrame& frame, RenderTexture& input, RenderTexture& output, float sigma, int kernelSize, const Vector2& direction)
    {
      frame.graph->AddPass({ RenderGraph::Read(input.resource), RenderGraph::Write(output.resource) }, [&] {
        CommandContext::ShaderBinder binder = BeginFullScreen(frame, L"GaussianBlur.PS.hlsl", output);
        binder.BindSRV("gTexture"_id, input.srvIndex);
        binder.BindConstants("gParam"_id, GaussianBlurParam{ sigma, kernelSize, direction });
        DrawFullScreen(frame);
      });
    }

    void ExecuteGaussianBlur(const PostEffectFrame& frame, const EffectParam& param, RenderTexture& input, RenderTexture& output)
    {
      const GaussianBlurParam& blur = std::get<GaussianBlurParam>(param);
      RenderTexture& vertical = frame.graph->Acquire(RenderGraph::DescOf(input));
      BlurPass(frame, input, vertical, blur.sigma, blur.kernelSize, { 0.0f, 1.0f });
      BlurPass(frame, vertical, output, blur.sigma, blur.kernelSize, { 1.0f, 0.0f });
      frame.graph->Release(vertical);
    }

    /// <summary>
    /// 明るい所を半分ずつ縮小しながらぼかし、拡大しながら混ぜて元の画像に足す
    /// </summary>
    void ExecuteBloom(const PostEffectFrame& frame, const EffectParam& param, RenderTexture& input, RenderTexture& output)
    {
      // 8 段目の 1 テクセルは入力の 256 画素。1080p ではこれで光が画面全体に届く
      constexpr int kMaxMips = 8;

      BloomParam     bloom   = std::get<BloomParam>(param);
      RenderGraph&   graph   = *frame.graph;
      ShaderLibrary& library = frame.dx12->GetShaderLibrary();
      // tint は名前に color を含まないので、Run の自動の変換に掛からない
      if (frame.linear) {
        const Color tint = Color(bloom.tint.x, bloom.tint.y, bloom.tint.z).ToLinear();
        bloom.tint = { tint.r, tint.g, tint.b };
      }
      const auto        shader  = [&library](const wchar_t* entry) -> const Shader& { return *library.Get({ L"Bloom.PS.hlsl", ShaderStage::Pixel, entry }); };

      // 半分の解像度から始め、長い辺が 4 画素を下回る前に止める（Unity URP と同じ数え方）
      const uint32_t longSide = (std::max)(input.width, input.height) / 2;
      const int      mipCount = std::clamp(static_cast<int>(std::bit_width(longSide)) - 2, 1, kMaxMips);

      // 8bit だと薄い光の階調が足りないので浮動小数にする（1 画素 4 バイトは入力と同じ）
      std::array<RenderTexture*, kMaxMips> mips{};
      for (int i = 0; i < mipCount; ++i) {
        mips[i] = &graph.Acquire({ (std::max)(1u, input.width >> (i + 1)), (std::max)(1u, input.height >> (i + 1)), DXGI_FORMAT_R11G11B10_FLOAT });
      }

      const auto draw = [&](const wchar_t* entry, RenderTexture& source, RenderTexture& target, BlendMode blend) {
        graph.AddPass({ RenderGraph::Read(source.resource), RenderGraph::Write(target.resource) }, [&] {
          CommandContext::ShaderBinder binder = BeginFullScreen(frame, shader(entry), target, blend);
          binder.BindSRV("gTexture"_id, source.srvIndex);
          binder.BindConstants("gParam"_id, bloom);
          DrawFullScreen(frame);
        });
      };

      draw(L"Prefilter", input, *mips[0], BlendMode::Opaque);
      for (int i = 1; i < mipCount; ++i) {
        draw(L"Downsample", *mips[i - 1], *mips[i], BlendMode::Opaque);
      }
      // Upsample が α に入れた割合で、1 段大きいミップと混ぜる
      for (int i = mipCount - 1; i > 0; --i) {
        draw(L"Upsample", *mips[i], *mips[i - 1], BlendMode::Alpha);
      }

      graph.AddPass({ RenderGraph::Read(input.resource), RenderGraph::Read(mips[0]->resource), RenderGraph::Write(output.resource) }, [&] {
        CommandContext::ShaderBinder binder = BeginFullScreen(frame, shader(L"Combine"), output);
        binder.BindSRV("gTexture"_id, input.srvIndex);
        binder.BindSRV("gBloomTexture"_id, mips[0]->srvIndex);
        binder.BindConstants("gParam"_id, bloom);
        DrawFullScreen(frame);
      });

      for (int i = 0; i < mipCount; ++i) {
        graph.Release(*mips[i]);
      }
    }

#ifdef TAKO_EDITOR
    std::vector<std::string> ProfileNames() {
      std::vector<std::string> names;
      std::error_code ec;
      for (const auto& entry : std::filesystem::directory_iterator(kProfileDirectory, ec)) {
        if (entry.path().extension() == ".json") {
          names.push_back(entry.path().stem().string());
        }
      }
      return names;
    }

    /// <summary>
    /// 一覧の表示名（マテリアルを使うものは「マテリアル (シェーダー)」）
    /// </summary>
    std::string DisplayName(const PostEffectInstance& effect)
    {
      return effect.material ? std::format("{} ({})", effect.material->name, effect.name) : effect.name;
    }

    // パラメータの型ごとの編集 UI
    void DrawParam(std::monostate&) {}
    void DrawParam(WhiteNoiseParam&) {}

    void DrawParam(VignetteParam& param)
    {
      UI::DragFloat("Vignette Power", &param.power, 0.01f, 0.0f, 10.0f);
      UI::DragFloat("Vignette Range", &param.range, 0.01f, 0.0f, 100.0f);
      UI::ColorEdit3("Vignette Color", &param.color.x);
    }

    void DrawParam(BloomParam& param)
    {
      UI::DragFloat("Bloom Intensity", &param.intensity, 0.01f, 0.0f, 10.0f);
      UI::DragFloat("Bloom Threshold", &param.threshold, 0.01f, 0.0f, 1.0f);
      UI::DragFloat("Bloom Scatter", &param.scatter, 0.01f, 0.0f, 1.0f);
      UI::ColorEdit3("Bloom Tint", &param.tint.x);
    }

    void DrawParam(FogParam& param)
    {
      UI::ColorEdit4("FogColor", &param.color.r);
      UI::DragFloat("Density", &param.density, 0.001f, 0.0f, 1.0f);
    }

    void DrawParam(RadialBlurParam& param)
    {
      UI::DragFloat2("RadialBlur Center", &param.center.x, 0.01f, 0.0f, 1.0f, "%.3f");
      UI::DragFloat("RadialBlur Width", &param.blurWidth, 0.001f, 0.0f, 1.0f, "%.3f");
      UI::DragInt("RadialBlur Sample Count", &param.sampleCount, 1.0f, 1, 1024, "%d");
    }

    void DrawParam(BWFilterParam& param)
    {
      UI::DragFloat("BWFilter Threshold", &param.threshold, 0.01f, 0.0f, 1.0f, "%.2f");
    }

    void DrawParam(RGBSplitParam& param)
    {
      UI::DragFloat2("Red Offset", &param.redOffset.x, 0.01f, -1.0f, 1.0f);
      UI::DragFloat2("Green Offset", &param.greenOffset.x, 0.01f, -1.0f, 1.0f);
      UI::DragFloat2("Blue Offset", &param.blueOffset.x, 0.01f, -1.0f, 1.0f);
      UI::DragFloat("RGBSplit Intensity", &param.intensity, 0.01f, 0.0f, 1.0f);
    }

    void DrawParam(LuminanceOutlineParam& param)
    {
      UI::DragFloat("LuminanceBasedOutline Thickness", &param.outlineThickness, 0.01f, 0.0f, 100.0f, "%.2f");
    }

    void DrawParam(DepthOutlineParam& param)
    {
      UI::DragFloat("DepthBasedOutline Thickness", &param.outlineThickness, 0.01f, 0.0f, 100.0f, "%.2f");
    }

    void DrawParam(DissolveParam& param)
    {
      UI::DragFloat("Dissolve Threshold", &param.threshold, 0.01f, 0.0f, 1.0f);
      UI::DragFloat("Edge Thickness", &param.edgeThickness, 0.01f, 0.0f, 1.0f);
      UI::ColorEdit4("Edge Color", &param.edgeColor.r);
    }

    void DrawParam(GaussianBlurParam& param)
    {
      UI::DragFloat("Blur Sigma", &param.sigma, 0.01f, 0.0f, 50.0f);
      UI::DragInt("Blur Kernel Size", &param.kernelSize, 1.0f, 1, 100);
    }
#endif

  } // anonymous namespace

  std::unique_ptr<PostEffectManager> PostEffectManager::instance_ = nullptr;

  PostEffectManager* PostEffectManager::GetInstance()
  {
    if (!instance_) {
      instance_ = std::make_unique<PostEffectManager>(Token{});
    }
    return instance_.get();
  }

  void PostEffectManager::Initialize(DX12Basic* dx12)
  {
    dx12_ = dx12;
    RegisterBuiltinEffects();
  }

  void PostEffectManager::Finalize()
  {
    instance_.reset();
  }

  uint32_t PostEffectManager::AddEffect(std::string_view name, uint32_t maskId)
  {
    const PostEffectDefinition* definition = FindPostEffect(name);
    if (!definition) {
      Logger::Log("PostEffect not registered: %.*s", static_cast<int>(name.size()), name.data());
      return 0;
    }
    return stack_.Add(name, definition->defaultParam, maskId);
  }

  uint32_t PostEffectManager::AddEffect(std::string_view name, const EffectParam& param, uint32_t maskId)
  {
    const uint32_t id = AddEffect(name, maskId);
    if (id != 0) {
      SetEffectParam(id, param);
    }
    return id;
  }

  uint32_t PostEffectManager::AddMaterialEffect(std::string_view material, uint32_t maskId)
  {
    std::shared_ptr<const PostEffectMaterial> loaded = MaterialLibrary::GetInstance()->LoadPostEffect(std::string(material));
    if (!loaded) {
      Logger::Log("PostEffect material not found: %.*s", static_cast<int>(material.size()), material.data());
      return 0;
    }
    const uint32_t id = AddEffect(loaded->shader, maskId);
    if (PostEffectInstance* effect = stack_.Find(id)) {
      effect->material = std::move(loaded);
      // 次の Update を待つと 1 フレームだけシェーダーの既定値で描かれるので、すぐ作る
      Resolve(*effect);
    }
    return id;
  }

  void PostEffectManager::RemoveEffect(uint32_t id)
  {
    stack_.Remove(id);
    temporaryEffects_.erase(id);
  }

  void PostEffectManager::ClearEffects()
  {
    stack_.Clear();
    temporaryEffects_.clear();
    loadedProfile_.clear();
  }

  uint32_t PostEffectManager::ApplyTemporaryEffect(std::string_view name, float duration, const EffectParam& param, EasingType easing, uint32_t maskId)
  {
    uint32_t id = 0;
    for (const auto& temporary : temporaryEffects_) {
      const PostEffectInstance* effect = stack_.Find(temporary.first);
      if (effect && !effect->material && effect->name == name && effect->maskId == maskId) {
        id = temporary.first;
        break;
      }
    }
    if (id == 0) {
      id = AddEffect(name, param, maskId);
    }
    if (id == 0 || !SetEffectParam(id, param)) {
      return 0;
    }
    temporaryEffects_[id] = { duration, 0.0f, easing, param };
    Resolve(*stack_.Find(id));
    return id;
  }

  uint32_t PostEffectManager::ApplyTemporaryMaterialEffect(std::string_view material, float duration, EasingType easing, uint32_t maskId)
  {
    uint32_t id = 0;
    for (const auto& temporary : temporaryEffects_) {
      const PostEffectInstance* effect = stack_.Find(temporary.first);
      if (effect && effect->material && effect->material->name == material && effect->maskId == maskId) {
        id = temporary.first;
        break;
      }
    }
    if (id == 0) {
      id = AddMaterialEffect(material, maskId);
    }
    if (id == 0) {
      return 0;
    }
    temporaryEffects_[id] = { duration, 0.0f, easing, {} };
    Resolve(*stack_.Find(id));
    return id;
  }

  void PostEffectManager::Resolve(PostEffectInstance& effect)
  {
    ResolvePostEffectValues(effect);
    const auto temporary = temporaryEffects_.find(effect.id);
    if (temporary == temporaryEffects_.end()) {
      return;
    }
    // .shader.json のエフェクトは作り直した値から、型付きのエフェクトは開始時の値から弱める
    const TemporaryEffectInfo&  info       = temporary->second;
    const float                 fadeFactor = 1.0f - ApplyEasing(info.elapsedTime / info.duration, info.easing);
    const PostEffectDefinition* definition = FindPostEffect(effect.name);
    const EffectParam&          base       = std::holds_alternative<PropertyBlock>(effect.param) ? effect.param : info.baseParam;
    effect.param = ApplyFadeToParam(base, fadeFactor, definition ? std::span<const ShaderParamId>(definition->fadeValues) : std::span<const ShaderParamId>());
  }

  void PostEffectManager::Update(float deltaTime)
  {
    // .shader.json を消した・名前を変えたなどで定義が無くなったエフェクトは外す
    std::vector<uint32_t> orphaned;
    for (const PostEffectInstance& effect : stack_.GetEffects()) {
      if (!FindPostEffect(effect.name)) {
        orphaned.push_back(effect.id);
#ifdef TAKO_EDITOR
        LogToConsole(std::format("PostEffect: '{}' was removed from the stack because it is no longer registered", effect.name), DebugUIManager::LogType::Warning);
#endif
      }
    }
    for (const uint32_t id : orphaned) {
      RemoveEffect(id);
    }

    for (auto it = temporaryEffects_.begin(); it != temporaryEffects_.end();) {
      it->second.elapsedTime += deltaTime;
      if (it->second.elapsedTime >= it->second.duration) {
        stack_.Remove(it->first);
        it = temporaryEffects_.erase(it);
        continue;
      }
      ++it;
    }

    // マテリアルの編集・PS のホットリロード・フェードを反映する
    for (PostEffectInstance& effect : stack_.GetEffects()) {
      Resolve(effect);
    }
  }

  void PostEffectManager::CancelTemporaryEffect(uint32_t id)
  {
    if (temporaryEffects_.erase(id) > 0) {
      stack_.Remove(id);
    }
  }

  bool PostEffectManager::SetEffectParam(uint32_t id, const EffectParam& param)
  {
    PostEffectInstance* effect = stack_.Find(id);
    if (!effect || effect->param.index() != param.index()) {
      Logger::Log("PostEffect parameter mismatch (id %u)", id);
      return false;
    }
    // .shader.json のエフェクトの param は Resolve で作り直すので、値は上書きとして持つ
    if (const PropertyBlock* block = std::get_if<PropertyBlock>(&param)) {
      effect->overrides.Clear();
      effect->overrides.SetValues(block->layout->SerializeValues(block->bytes));
      Resolve(*effect);
      return true;
    }
    effect->param = param;
    return true;
  }

  bool PostEffectManager::SetEffectValues(uint32_t id, std::string_view name, std::span<const float> values)
  {
    PostEffectInstance*  effect   = stack_.Find(id);
    const PropertyBlock* defaults = effect ? FindDefaults(effect->name) : nullptr;
    if (!defaults || !defaults->layout->Find(MakeShaderParamId(name))) {
      Logger::Log("PostEffect value not found: %.*s (id %u)", static_cast<int>(name.size()), name.data(), id);
      return false;
    }
    // 描画物の値と同じ書き方（整数への変換・成分の過不足）にそろえる
    effect->overrides.SetValues(name, values);
    Resolve(*effect);
    return true;
  }

  void PostEffectManager::SetDissolveMaskTex(const std::string& textureName)
  {
    if (!textureName.empty()) {
      dissolveMaskSrvIndex_ = TextureManager::GetInstance()->GetSRVIndex(textureName);
    }
  }

  void PostEffectManager::SetDissolveBaseTex(const std::string& textureName)
  {
    if (!textureName.empty()) {
      dissolveBaseSrvIndex_ = TextureManager::GetInstance()->GetSRVIndex(textureName);
    }
  }

  void PostEffectManager::RegisterBuiltinEffects()
  {
    RegisterPostEffect("GrayScale", { .pixelShader = L"GrayScale.PS.hlsl" });
    RegisterPostEffect("Vignette", { .pixelShader = L"Vignette.PS.hlsl", .defaultParam = VignetteParam{ .power = 0.0f, .range = 20.0f } });
    RegisterPostEffect("RadialBlur", { .pixelShader = L"RadialBlur.PS.hlsl", .defaultParam = RadialBlurParam{ .center = { 0.5f, 0.5f }, .blurWidth = 0.0f, .sampleCount = 8 } });
    RegisterPostEffect("RGBSplit", { .pixelShader = L"RGBSplit.PS.hlsl", .defaultParam = RGBSplitParam{} });
    RegisterPostEffect("BWFilter", { .pixelShader = L"BWFilter.PS.hlsl", .defaultParam = BWFilterParam{ .threshold = 0.5f } });
    RegisterPostEffect("LuminanceBasedOutline", { .pixelShader = L"LuminanceBasedOutline.PS.hlsl", .defaultParam = LuminanceOutlineParam{ .outlineThickness = 1.0f } });

    RegisterPostEffect("DepthBasedOutline", {
      .pixelShader  = L"DepthBasedOutline.PS.hlsl",
      .defaultParam = DepthOutlineParam{ .outlineThickness = 1.0f },
      .usesDepth    = true,
      .setup        = [](const PostEffectFrame& frame, EffectParam& param, CommandContext::ShaderBinder&) {
        std::get<DepthOutlineParam>(param).projectionInverse = Mat4x4::Inverse(frame.camera->GetProjectionMatrix());
      },
    });

    RegisterPostEffect("Fog", {
      .pixelShader  = L"Fog.PS.hlsl",
      .defaultParam = FogParam{ .color = { 1.0f, 1.0f, 1.0f, 1.0f }, .density = 0.0f },
      .usesDepth    = true,
      .setup        = [](const PostEffectFrame& frame, EffectParam&, CommandContext::ShaderBinder& binder) {
        struct CameraConstants {
          float nearPlane;
          float farPlane;
        };
        binder.BindConstants("gCamera"_id, CameraConstants{ frame.camera->GetNearClip(), frame.camera->GetFarClip() });
      },
    });

    RegisterPostEffect("Bloom", { .defaultParam = BloomParam{ .intensity = 1.0f, .threshold = 0.9f, .scatter = 0.7f }, .execute = ExecuteBloom });

    RegisterPostEffect("Dissolve", {
      .pixelShader  = L"Dissolve.PS.hlsl",
      .defaultParam = DissolveParam{ .edgeColor = { 0.0f, 0.0f, 0.0f, 1.0f } },
      .setup        = [this](const PostEffectFrame&, EffectParam&, CommandContext::ShaderBinder& binder) {
        // 登録はテクスチャの読み込みより前なので、未設定ならここでエンジン既定のテクスチャを引く
        TextureManager* textureManager = TextureManager::GetInstance();
        binder.BindSRV("gMaskTexture"_id, dissolveMaskSrvIndex_ != 0 ? dissolveMaskSrvIndex_ : textureManager->GetEngineDefaultSRVIndex("noise0.png"));
        binder.BindSRV("gBaseTexture"_id, dissolveBaseSrvIndex_ != 0 ? dissolveBaseSrvIndex_ : textureManager->GetEngineDefaultSRVIndex("black.png"));
      },
    });

    RegisterPostEffect("WhiteNoise", {
      .pixelShader  = L"WhiteNoise.PS.hlsl",
      .defaultParam = WhiteNoiseParam{},
      .setup        = [](const PostEffectFrame&, EffectParam& param, CommandContext::ShaderBinder&) {
        std::get<WhiteNoiseParam>(param).time = FrameTimer::GetInstance()->GetGameTime();
      },
    });

    RegisterPostEffect("GaussianBlur", { .defaultParam = GaussianBlurParam{ .sigma = 2.0f, .kernelSize = 9 }, .execute = ExecuteGaussianBlur });
  }

  //------------------------------- プロファイル -------------------------------//

  bool PostEffectManager::SaveProfile(const std::string& name) const
  {
    std::error_code ec;
    std::filesystem::create_directories(kProfileDirectory, ec);
    std::ofstream ofs(ProfilePath(name));
    if (!ofs) {
      Logger::Log("PostEffect profile save failed: %s", name.c_str());
      return false;
    }
    ofs << SerializeProfile() << std::endl;
    return true;
  }

  std::string PostEffectManager::SerializeProfile() const
  {
    json effects = json::array();
    for (const PostEffectInstance& effect : stack_.GetEffects()) {
      if (temporaryEffects_.contains(effect.id)) {
        continue;
      }
      json entry = { { "Name", effect.name } };
      if (effect.material) {
        entry["Material"] = effect.material->name;
      }
      // .shader.json のエフェクトは上書きした値だけ（書いていない値はマテリアルかシェーダーの Defaults に追従する）
      if (const PropertyBlock* defaults = FindDefaults(effect.name)) {
        if (json values = SerializeOverrides(*defaults->layout, effect.overrides); !values.empty()) {
          entry["Param"] = std::move(values);
        }
      }
      else {
        std::visit([&entry]<class T>(const T& value) {
          if constexpr (SerializableParam<T>) {
            entry["Param"] = value;
          }
        }, effect.param);
      }
      if (effect.maskId != 0) {
        entry["MaskId"] = effect.maskId;
      }
      if (!effect.enabled) {
        entry["Enabled"] = false;
      }
      effects.push_back(std::move(entry));
    }
    return json{ { "Effects", effects } }.dump(4);
  }

  void PostEffectManager::CollectUnsavedChanges(std::vector<std::string>& out) const
  {
#ifdef TAKO_EDITOR
    if (profileTracker_.IsEdited()) {
      out.push_back(std::format("PostEffect Editor: {}", profileName_[0] != '\0' ? profileName_.data() : "(unnamed profile)"));
    }
#else
    (void)out;
#endif
  }

  bool PostEffectManager::LoadProfile(const std::string& name)
  {
    loadedProfile_ = name;
    std::ifstream ifs(ProfilePath(name));
    if (!ifs) {
      Logger::Log("PostEffect profile not found: %s", name.c_str());
      return false;
    }
    if (!ApplyProfile(std::string(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>()))) {
      Logger::Log("PostEffect profile load failed: %s", name.c_str());
      return false;
    }

#ifdef TAKO_EDITOR
    if (profileTracker_.IsEdited()) {
      LogToConsole(std::format("PostEffect: unsaved profile changes were overwritten by loading '{}'", name), DebugUIManager::LogType::Warning);
    }
    profileTracker_.Reset();
#endif
    // Save の既定の保存先を、今読み込んだプロファイルにする
    std::ranges::fill(profileName_, '\0');
    name.copy(profileName_.data(), profileName_.size() - 1);
    return true;
  }

  bool PostEffectManager::ApplyProfile(const std::string& profile)
  {
    // 手編集された JSON の型不一致などは例外になるため、そこまでの適用を残して中断する
    try {
      const json root = json::parse(profile);

      // 一時エフェクトはプロファイルに入らないので、時間切れまで末尾に残す
      std::vector<PostEffectInstance> temporaries;
      for (PostEffectInstance& effect : stack_.GetEffects()) {
        if (temporaryEffects_.contains(effect.id)) {
          temporaries.push_back(std::move(effect));
        }
      }
      stack_.Clear();

      for (const json& entry : root.at("Effects")) {
        // マテリアルのシェーダーを替えていても、マテリアルの今のシェーダーで置く
        std::shared_ptr<const PostEffectMaterial> material;
        if (const auto materialName = entry.find("Material"); materialName != entry.end()) {
          material = MaterialLibrary::GetInstance()->LoadPostEffect(materialName->get<std::string>());
          if (!material) {
            Logger::Log("PostEffect profile: material not found: %s", materialName->get<std::string>().c_str());
            continue;
          }
        }
        const uint32_t      id     = stack_.Add(material ? material->shader : entry.at("Name").get<std::string>(), entry.value("MaskId", 0u));
        PostEffectInstance* effect = stack_.Find(id);
        if (!effect) {
          continue;
        }
        effect->enabled  = entry.value("Enabled", true);
        effect->material = std::move(material);
        // .shader.json のエフェクトの Param は上書きした値（前の形式の全ての値も、全てを上書きしたものとして読める）
        if (const auto value = entry.find("Param"); value != entry.end()) {
          if (std::holds_alternative<PropertyBlock>(effect->param)) {
            effect->overrides.SetValues(*value);
          }
          else {
            std::visit([&value]<class T>(T& typed) {
              if constexpr (SerializableParam<T>) {
                value->get_to(typed);
              }
            }, effect->param);
          }
        }
        Resolve(*effect);
      }

      std::ranges::move(temporaries, std::back_inserter(stack_.GetEffects()));
      return true;
    }
    catch (const json::exception& e) {
      Logger::Log("PostEffect profile apply failed: %s", e.what());
      return false;
    }
  }

  //------------------------------- 編集 UI -------------------------------//

#ifdef TAKO_EDITOR
  std::span<const ShortcutBinding<PostEffectManager>> PostEffectManager::Shortcuts()
  {
    static constexpr ShortcutBinding<PostEffectManager> kShortcuts[] = {
      { ImGuiMod_Ctrl | ImGuiKey_S, ImGuiInputFlags_None, "Save the profile (when a profile name is entered)", [](PostEffectManager& manager) {
        if (manager.profileName_[0] != '\0') {
          manager.SaveCurrentProfile();
        }
      } },
    };
    return kShortcuts;
  }

  bool PostEffectManager::SaveCurrentProfile()
  {
    const bool saved = SaveProfile(profileName_.data());
    LogToConsole(std::format("PostEffect profile {}: {}", saved ? "saved" : "save failed", profileName_.data()),
                 saved ? DebugUIManager::LogType::Info : DebugUIManager::LogType::Error);
    if (saved) {
      profileTracker_.MarkSaved();
    }
    return saved;
  }

  void PostEffectManager::RequestDeleteProfile()
  {
    const std::string name = profileName_.data();
    const std::string path = ProfilePath(name).generic_string();
    std::error_code   ec;
    if (!std::filesystem::exists(path, ec)) {
      LogToConsole(std::format("PostEffect profile not found: {}", name), DebugUIManager::LogType::Warning);
      return;
    }
    deletePrompt_.Request(std::format("Delete profile '{}'?\n{} will be moved to the Recycle Bin.", name, path), ICON_FA_TRASH_CAN "  Delete",
                          [this, name, path] {
      if (!MoveToRecycleBin({ path })) {
        LogToConsole(std::format("PostEffect profile delete failed: {}", name), DebugUIManager::LogType::Error);
        return;
      }
      // 読み込み中のプロファイルなら、ファイルが無いときと同じ空のスタックにする
      if (loadedProfile_ == name) {
        ClearEffects();
        profileTracker_.Reset();
      }
      profileName_.fill('\0');
      LogToConsole(std::format("PostEffect profile deleted: {}", name));
    });
  }

  std::vector<std::string> PostEffectManager::FindProfilesUsingEffect(const std::string& effect)
  {
    std::vector<std::string> names;
    for (const std::string& name : ProfileNames()) {
      std::ifstream ifs(ProfilePath(name));
      const json    root    = json::parse(ifs, nullptr, false);
      const auto    effects = root.find("Effects");
      if (effects == root.end() || !effects->is_array()) {
        continue;
      }
      // Material のある項目は、マテリアルの今のシェーダーで置かれる（MaterialLibrary::FindMaterialsUsingShader が見る）
      const bool isUsing = std::ranges::any_of(*effects, [&effect](const json& entry) {
        const auto entryName = entry.find("Name");
        return !entry.contains("Material") && entryName != entry.end() && entryName->is_string() && entryName->get<std::string>() == effect;
      });
      if (isUsing) {
        names.push_back(name);
      }
    }
    return names;
  }
#endif

  void PostEffectManager::DrawImgui(bool* isOpen)
  {
#ifdef TAKO_EDITOR
    ImGui::Begin(WindowTitle::kPostEffectEditor, isOpen);

    // UI を描く区間の前後で保存内容を比べて編集を検出する（この区間ではゲームのコードがスタックを変えない）
    profileTracker_.BeginSection();

    // 編集の比較は区間の最後なので、まだ編集していない区間の最初で保存する。パラメータは別タブで編集するので Save ボタンには付けない
    ProcessShortcuts(Shortcuts(), *this);

    if (ImGui::BeginTabBar("PostEffectTab")) {
      if (ImGui::BeginTabItem("PostEffect")) {
        DrawStackTab();
        ImGui::EndTabItem();
      }
      if (ImGui::BeginTabItem("PostEffectParam")) {
        DrawEffectParametersTab();
        ImGui::EndTabItem();
      }
      ImGui::EndTabBar();
    }

    profileTracker_.EndSection();
    ImGui::End();
#else
    (void)isOpen;
#endif
  }

#ifdef TAKO_EDITOR
  void PostEffectManager::DrawStackTab()
  {
    auto loadProfile = [this](const std::string& name) {
      // 破棄を選んだ後なので、LoadProfile の上書きの警告は出さない
      profileTracker_.Reset();
      const bool loaded = LoadProfile(name);
      LogToConsole(std::format("PostEffect profile {}: {}", loaded ? "loaded" : "load failed", name),
                   loaded ? DebugUIManager::LogType::Info : DebugUIManager::LogType::Error);
    };

    ImGui::SeparatorText(profileTracker_.IsEdited() ? "Profile *" : "Profile");
    ImGui::SetNextItemWidth(160.0f);
    ImGui::InputText("##ProfileName", profileName_.data(), profileName_.size());
    ImGui::SameLine();
    const bool hasName = profileName_[0] != '\0';
    ImGui::BeginDisabled(!hasName);
    if (UI::IconButton(ICON_FA_FLOPPY_DISK, "Save the profile (Ctrl+S)")) {
      SaveCurrentProfile();
    }
    ImGui::SameLine();
    if (UI::IconButton(ICON_FA_TRASH_CAN, "Delete the profile file (moves it to the Recycle Bin)")) {
      RequestDeleteProfile();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::SetNextItemWidth(160.0f);
    if (ImGui::BeginCombo("##Load", ICON_FA_FOLDER_OPEN "  Load...")) {
      for (const std::string& name : ProfileNames()) {
        if (ImGui::Selectable(name.c_str())) {
          unsavedPrompt_.RunOrConfirm(profileTracker_.IsEdited(), std::format("Profile '{}' has unsaved changes.", profileName_.data()), "Load",
                                      [loadProfile, name] { loadProfile(name); });
        }
      }
      ImGui::EndCombo();
    }

    std::function<bool()> save;
    if (hasName) {
      save = [this] { return SaveCurrentProfile(); };
    }
    unsavedPrompt_.Draw("Unsaved Changes##PostEffect", save);
    deletePrompt_.Draw("Delete Profile##PostEffect");

    ImGui::Separator();
    ImGui::Columns(2, "EffectColumns", true);

    // === 左パネル: 登録済みのエフェクト（同じものを何個でも追加できる） ===
    ImGui::Text("Available Effects");
    ImGui::Separator();
    ImGui::BeginChild("AvailableList", ImVec2(0, 200), true);
    for (const std::string& name : GetPostEffectNames()) {
      if (FindPostEffect(name)->hidden) {
        continue;
      }
      if (ImGui::Selectable(name.c_str(), selectedAvailableEffect_ == name)) {
        selectedAvailableEffect_ = name;
        selectedAvailableMaterial_.clear();
      }
    }
    // シェーダーの値違い（UE の Material Instance に相当）。Material Editor で作る
    ImGui::SeparatorText("Materials");
    for (const std::string& name : MaterialLibrary::GetInstance()->GetPostEffectMaterialNames()) {
      const std::shared_ptr<const PostEffectMaterial> material = MaterialLibrary::GetInstance()->LoadPostEffect(name);
      if (ImGui::Selectable(std::format("{} ({})", name, material->shader).c_str(), selectedAvailableMaterial_ == name)) {
        selectedAvailableMaterial_ = name;
        selectedAvailableEffect_.clear();
      }
    }
    ImGui::EndChild();

    ImGui::BeginDisabled(selectedAvailableEffect_.empty() && selectedAvailableMaterial_.empty());
    if (ImGui::Button(ICON_FA_PLUS "  Add Effect", ImVec2(-1, 0))) {
      selectedActiveEffect_ = selectedAvailableMaterial_.empty() ? AddEffect(selectedAvailableEffect_) : AddMaterialEffect(selectedAvailableMaterial_);
    }
    ImGui::EndDisabled();

    ImGui::NextColumn();

    // === 右パネル: スタック（上から順に掛ける） ===
    std::vector<PostEffectInstance>& effects = stack_.GetEffects();
    ImGui::Text("Active Effects");
    ImGui::Separator();
    ImGui::BeginChild("ActiveList", ImVec2(0, 200), true);
    if (effects.empty()) {
      ImGui::TextDisabled("No effects active");
    }
    for (size_t i = 0; i < effects.size(); ++i) {
      const PostEffectInstance& effect = effects[i];
      std::string label = std::format("{}. {}", i + 1, DisplayName(effect));
      if (effect.maskId != 0) {
        label += std::format(" [mask {}]", effect.maskId);
      }
      else if (const PostEffectDefinition* definition = FindPostEffect(effect.name); definition && definition->event) {
        label += std::format(" @{}", kRenderEventNames[static_cast<size_t>(*definition->event)]);
      }
      if (temporaryEffects_.contains(effect.id)) {
        label += " (temporary)";
      }
      if (!effect.enabled) {
        label += " (off)";
      }
      if (ImGui::Selectable(std::format("{}##{}", label, effect.id).c_str(), selectedActiveEffect_ == effect.id)) {
        selectedActiveEffect_ = effect.id;
      }
    }
    ImGui::EndChild();

    // 削除で要素がずれても使えるよう、選択は添字で持つ
    const size_t selected     = std::ranges::find(effects, selectedActiveEffect_, &PostEffectInstance::id) - effects.begin();
    bool         hasSelection = selected < effects.size();

    ImGui::BeginDisabled(!hasSelection);
    if (ImGui::Button(ICON_FA_TRASH_CAN "  Remove Effect", ImVec2(-1, 0))) {
      RemoveEffect(selectedActiveEffect_);
      selectedActiveEffect_ = 0;
      hasSelection = false;
    }
    ImGui::EndDisabled();

    ImGui::Spacing();
    ImGui::BeginDisabled(!hasSelection || selected == 0);
    if (ImGui::Button(ICON_FA_ARROW_UP "  Move Up", ImVec2(ImGui::GetContentRegionAvail().x * 0.5f, 0))) {
      std::swap(effects[selected], effects[selected - 1]);
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!hasSelection || selected + 1 >= effects.size());
    if (ImGui::Button(ICON_FA_ARROW_DOWN "  Move Down", ImVec2(-1, 0))) {
      std::swap(effects[selected], effects[selected + 1]);
    }
    ImGui::EndDisabled();

    ImGui::Spacing();
    if (ImGui::Button("Clear All", ImVec2(ImGui::GetContentRegionAvail().x * 0.5f, 0))) {
      ClearEffects();
      selectedActiveEffect_ = 0;
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(effects.empty());
    if (ImGui::Button("Reverse Order", ImVec2(-1, 0))) {
      std::ranges::reverse(effects);
    }
    ImGui::EndDisabled();

    ImGui::Columns(1);
  }

  void PostEffectManager::DrawEffectParametersTab()
  {
    std::vector<PostEffectInstance>& effects = stack_.GetEffects();
    if (effects.empty()) {
      ImGui::TextDisabled("No active effects to configure");
      ImGui::TextWrapped("Switch to the 'PostEffect' tab to enable effects first.");
      return;
    }

    for (size_t i = 0; i < effects.size(); ++i) {
      PostEffectInstance& effect = effects[i];
      ImGui::PushID(static_cast<int>(effect.id));
      if (ImGui::CollapsingHeader(std::format("[{}] {}", i + 1, DisplayName(effect)).c_str(), ImGuiTreeNodeFlags_DefaultOpen)) {
        UI::Checkbox("Enabled", &effect.enabled);
        int maskId = static_cast<int>(effect.maskId);
        if (UI::InputInt("Mask ID", &maskId)) {
          effect.maskId = static_cast<uint32_t>(std::clamp(maskId, 0, 255));
        }
        ImGui::SetItemTooltip("0 = whole screen. Otherwise applied to objects with the same Object3d::SetMaskId,\n"
                              "before transparent objects and whole-screen effects (the result can spread outside the objects).\n"
                              "Also applied to UI elements with the same Mask ID (UI Editor), in their draw order");
        if (const PropertyBlock* defaults = FindDefaults(effect.name)) {
          if (DrawMaterialValues(effect, *defaults)) {
            Resolve(effect);
          }
        }
        else {
          std::visit([]<class T>(T& param) {
            if constexpr (!std::is_same_v<T, PropertyBlock>) {
              DrawParam(param);
            }
          }, effect.param);
        }
      }
      ImGui::PopID();
    }
  }

  bool PostEffectManager::DrawMaterialValues(PostEffectInstance& effect, const PropertyBlock& defaults)
  {
    MaterialLibrary* library = MaterialLibrary::GetInstance();
    bool             changed = false;

    // UE の Post Process Volume に Material Instance を置くのと同じ。マテリアル自体は Material Editor で直す
    const std::string current = effect.material ? effect.material->name : std::string();
    if (UI::BeginCombo("Material", current.empty() ? "(shader defaults)" : current.c_str())) {
      if (ImGui::Selectable("(shader defaults)", current.empty())) {
        effect.material.reset();
        changed = true;
      }
      for (const std::string& name : library->GetPostEffectMaterialNames()) {
        if (ImGui::Selectable(name.c_str(), name == current)) {
          effect.material = library->LoadPostEffect(name);
          changed = true;
        }
      }
      ImGui::EndCombo();
    }
    ImGui::SetItemTooltip("Values come from the material (Material Editor), then the checked values below.\nEditing the material changes every effect that uses it");

    // チェックを入れた値だけこのインスタンスで上書きする（外すとマテリアルの値に戻る。Unity の Volume の Override と同じ）
    std::vector<uint8_t> bytes = defaults.bytes;
    if (effect.material) {
      effect.material->values.Apply(*defaults.layout, bytes);
    }
    const json inherited = defaults.layout->SerializeValues(bytes);
    const json overrides = SerializeOverrides(*defaults.layout, effect.overrides);
    for (const MaterialProperty& property : defaults.layout->properties) {
      if (property.type == MaterialProperty::Type::Unsupported) {
        continue;
      }
      const auto          found = overrides.find(property.name);
      std::optional<json> value = found != overrides.end() ? std::optional<json>(*found) : std::nullopt;
      if (OverrideField<json>(property.name.c_str(), value, inherited.value(property.name, json()), [&](const char*, json& edited) { return defaults.layout->DrawValueImGui(property, edited); })) {
        if (value) {
          effect.overrides.SetValues(json{ { property.name, *value } });
        }
        else {
          effect.overrides.Clear(property.name);
        }
        changed = true;
      }
    }
    return changed;
  }
#endif

  //------------------------------- 一時エフェクトのフェード -------------------------------//

  float PostEffectManager::ApplyEasing(float t, EasingType type) const
  {
    t = std::clamp(t, 0.0f, 1.0f);
    switch (type) {
    case EasingType::Linear:
      return Ease::Linear(t);
    case EasingType::EaseOut:
      return Ease::OutQuad(t);
    case EasingType::EaseIn:
      return Ease::InQuad(t);
    case EasingType::EaseInOut:
      return Ease::InOutQuad(t);
    default:
      return t;
    }
  }

  EffectParam PostEffectManager::ApplyFadeToParam(const EffectParam& param, float fadeFactor, std::span<const ShaderParamId> fadeValues) const
  {
    return std::visit([fadeFactor, fadeValues](auto&& arg) -> EffectParam {
      using T = std::decay_t<decltype(arg)>;

      if constexpr (std::is_same_v<T, VignetteParam>) {
        VignetteParam result = arg;
        result.power *= fadeFactor;
        return result;
      }
      else if constexpr (std::is_same_v<T, BloomParam>) {
        BloomParam result = arg;
        result.intensity *= fadeFactor;
        return result;
      }
      else if constexpr (std::is_same_v<T, RadialBlurParam>) {
        RadialBlurParam result = arg;
        result.blurWidth *= fadeFactor;
        return result;
      }
      else if constexpr (std::is_same_v<T, RGBSplitParam>) {
        RGBSplitParam result = arg;
        result.intensity *= fadeFactor;
        return result;
      }
      else if constexpr (std::is_same_v<T, GaussianBlurParam>) {
        GaussianBlurParam result = arg;
        result.sigma *= fadeFactor;
        return result;
      }
      else if constexpr (std::is_same_v<T, PropertyBlock>) {
        PropertyBlock result = arg;
        for (const ShaderParamId id : fadeValues) {
          const MaterialProperty* property = result.layout ? result.layout->Find(id) : nullptr;
          if (!property || property->type != MaterialProperty::Type::Float || property->offset + property->components * sizeof(float) > result.bytes.size()) {
            continue;
          }
          for (uint32_t c = 0; c < property->components; ++c) {
            uint8_t* target = result.bytes.data() + property->offset + c * sizeof(float);
            float    value  = 0.0f;
            std::memcpy(&value, target, sizeof(value));
            value *= fadeFactor;
            std::memcpy(target, &value, sizeof(value));
          }
        }
        return result;
      }
      else {
        return arg;
      }
      }, param);
  }

} // namespace Tako
