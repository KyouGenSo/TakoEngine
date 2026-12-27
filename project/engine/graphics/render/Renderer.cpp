#include "Renderer.h"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <format>
#include <iterator>
#include <string>
#include <tuple>

#include "Camera.h"
#include "DX12Basic.h"
#include "FrameTimer.h"
#include "Mat4x4Func.h"
#include "Material.h"
#include "MaterialPropertyBlock.h"
#include "MaterialPropertyLayout.h"
#include "ShaderLibrary.h"
#include "ShadowRenderer.h"
#include "TextureManager.h"
#include "WinApp.h"

namespace Tako {

  std::unique_ptr<Renderer> Renderer::instance_ = nullptr;

  Renderer* Renderer::GetInstance()
  {
    if (!instance_) {
      instance_ = std::make_unique<Renderer>(Token{});
    }
    return instance_.get();
  }

  void Renderer::Initialize(DX12Basic* dx12)
  {
    dx12_ = dx12;

    light_ = std::make_unique<Light>();
    light_->Initialize(dx12_);
    skyLight_ = std::make_unique<SkyLight>(dx12_);

    screenView_ = Mat4x4::MakeIdentity();
    OnResize(Vector2(static_cast<float>(WinApp::clientWidth), static_cast<float>(WinApp::clientHeight)));

    RegisterBuiltinShaders();
  }

  void Renderer::Finalize()
  {
    light_.reset();
    skyLight_.reset();
    instance_.reset();
  }

  void Renderer::Update()
  {
    camera_->SetViewProjectionMatrix(camera_->GetViewMatrix() * camera_->GetProjectionMatrix());
    mainView_ = MakeView(*camera_, { static_cast<float>(dx12_->GetSceneWidth()), static_cast<float>(dx12_->GetSceneHeight()) });
  }

  void Renderer::BeginFrame()
  {
    sceneList_.Clear();
    light_->BeginFrame();
    skyLight_->BeginFrame();
    // 元のシェーダーが .shader.json で登録し直されることがあるので、毎フレーム写す
    SetDefaultModelShader(defaultModelShader_.GetName());
  }

  void Renderer::Submit(const DrawItem& item)
  {
    assert(current_ && "Renderer: Submit outside BeginSubmit/EndSubmit");
    assert(item.material && "Renderer: DrawItem without material");
    if (current_) {
      current_->Add(item);
    }
  }

  void Renderer::RenderShadows(const DrawList& list)
  {
    // 影を止めていても、受ける側へ渡す定数（影なし）はここで更新する
    ShadowRenderer* shadow = ShadowRenderer::GetInstance();
    shadow->Prepare();
    const std::span<const ShadowRenderer::ShadowView> views = shadow->GetViews();
    if (views.empty()) {
      return;
    }

    CommandContext& context  = dx12_->GetContext();
    FrameProfiler&  profiler = dx12_->GetProfiler();
    for (const ShadowRenderer::ShadowView& view : views) {
      // 名前はアトラスの区画の番号にする（1 フレームおきに描き直すカスケードも、同じ名前のままになる）
      std::string label;
      if (profiler.IsEnabled() && view.size > 0) {
        const uint32_t grid = view.isLocal ? ShadowRenderer::kLocalGrid : ShadowRenderer::kCascadeGrid;
        label = std::format("{} {}", view.isLocal ? "Local" : "Cascade", (view.y / view.size) * grid + view.x / view.size);
      }
      const ProfileScope scope(profiler, label);
      shadow->BeginView(view);
      GraphicsPipelineDesc current{};
      bool hasCurrent = false;
      for (const DrawItem& item : list.GetItems()) {
        GraphicsPipelineDesc pipeline;
        // 影の視点は 1 回ずつしか描かないので、DrawList の使い回しを通さずその場で判定する
        if (!item.castShadow || (frustumCulling_ && !view.frustum.Intersects(item.boundsCenter, item.boundsRadius)) ||
            !item.material->GetPipeline(ShaderPass::ShadowCaster, item.instanceSrv != 0, pipeline)) {
          continue;
        }
        if (!hasCurrent || !(pipeline == current)) {
          context.SetGraphicsPipeline(pipeline);
          context.Graphics().BindCBV("gShadowCaster"_id, view.constants);
          current = pipeline;
          hasCurrent = true;
        }
        DrawItemGeometry(item, nullptr);
      }
    }
    shadow->EndShadowPass();
  }

  void Renderer::SortItems(const DrawList& list, const RenderView& view, const DrawFilter& filter)
  {
    const std::span<const DrawItem> items = list.GetItems();
    // 同じ視点で何回もパスを描くので、範囲の判定は一覧が覚えている結果を使う（空なら全部描く）
    const std::span<const uint8_t> visibility = frustumCulling_ ? list.GetVisibility(view.frustum) : std::span<const uint8_t>{};

    sortEntries_.clear();
    for (uint32_t i = 0; i < items.size(); ++i) {
      if (!visibility.empty() && !visibility[i]) {
        continue;
      }
      const DrawItem& item = items[i];
      if (frustumCulling_ && filter.within && !filter.within->Intersects(item.boundsCenter, item.boundsRadius)) {
        continue;
      }
      const std::optional<int32_t> queue = FilterQueue(item, filter);
      if (!queue) {
        continue;
      }
      // 半透明は奥から手前へ。不透明は登録順のまま描く
      float depthKey = 0.0f;
      if (*queue >= ShaderAsset::kQueueTransparent && item.depthSort) {
        const float dx = item.sortPosition.x - view.position.x;
        const float dy = item.sortPosition.y - view.position.y;
        const float dz = item.sortPosition.z - view.position.z;
        depthKey = -(dx * dx + dy * dy + dz * dz);
      }
      sortEntries_.push_back({ *queue, item.sortingOrder, depthKey, i });
    }
    std::stable_sort(sortEntries_.begin(), sortEntries_.end(), [](const SortEntry& a, const SortEntry& b) {
      return std::tie(a.queue, a.sortingOrder, a.depthKey) < std::tie(b.queue, b.sortingOrder, b.depthKey);
    });
  }

  void Renderer::RenderList(const DrawList& list, const RenderView& view, const DrawFilter& filter)
  {
    // ponytail: GetMaskRuns の区間ごとに呼ぶと、そのたびに絞り込みと並べ替えをやり直す。区間が増えて効くなら、並べた結果を区間の間で持ち回す
    SortItems(list, view, filter);
    const std::span<const DrawItem>  items   = list.GetItems();
    const size_t                     first   = (std::min)(static_cast<size_t>(filter.first), sortEntries_.size());
    const std::span<const SortEntry> entries = std::span<const SortEntry>(sortEntries_).subspan(first, (std::min)(static_cast<size_t>(filter.count), sortEntries_.size() - first));

    CommandContext& context = dx12_->GetContext();
    GraphicsPipelineDesc current{};
    bool hasCurrent = false;
    for (const SortEntry& entry : entries) {
      const DrawItem&      item     = items[entry.index];
      const Material&      material = filter.overrideMaterial ? *filter.overrideMaterial : *item.material;
      GraphicsPipelineDesc pipeline;
      // インスタンシング版のパスが無いシェーダー（.shader.json のもの）では、インスタンシングの描画物は描かない
      if (!material.GetPipeline(ShaderPass::Forward, item.instanceSrv != 0, pipeline)) {
        continue;
      }
      // 差し替えたマテリアルの描画設定はそのまま使う
      if (item.transparent && !filter.overrideMaterial) {
        pipeline.renderState.cull = CullMode::None;
        pipeline.renderState.depthWrite = false;
      }
      if (!hasCurrent || !(pipeline == current)) {
        context.SetGraphicsPipeline(pipeline);
        BindGlobals(view);
        current = pipeline;
        hasCurrent = true;
      }
      DrawItemGeometry(item, &material);

      // 2 番目以降のパスは同じ描画物を続けて描く（描画設定は各パスのもの）
      if (item.instanceSrv == 0) {
        for (const GraphicsPipelineDesc& extra : material.GetShader()->GetExtraForwardPasses()) {
          if (!(extra == current)) {
            context.SetGraphicsPipeline(extra);
            BindGlobals(view);
            current = extra;
          }
          DrawItemGeometry(item, &material);
        }
      }
    }
  }

  std::vector<Renderer::MaskRun> Renderer::GetMaskRuns(const DrawList& list, const RenderView& view, const DrawFilter& filter, std::span<const uint32_t> maskIds)
  {
    SortItems(list, view, filter);
    const std::span<const DrawItem> items = list.GetItems();
    std::vector<MaskRun>            runs;
    for (uint32_t i = 0; i < sortEntries_.size(); ++i) {
      // 有効なエフェクトの無い maskId は、マスク無しと同じ描き方にする
      const uint32_t itemMaskId = items[sortEntries_[i].index].maskId;
      const uint32_t maskId     = std::ranges::find(maskIds, itemMaskId) != maskIds.end() ? itemMaskId : 0;
      if (runs.empty() || runs.back().maskId != maskId) {
        runs.push_back({ maskId, i, 0 });
      }
      ++runs.back().count;
    }
    return runs;
  }

  bool Renderer::AnyMatches(const DrawList& list, const DrawFilter& filter) const
  {
    return std::ranges::any_of(list.GetItems(), [&filter](const DrawItem& item) { return FilterQueue(item, filter).has_value(); });
  }

  bool Renderer::AnyDeclares(const DrawList& list, const DrawFilter& filter, const char* name) const
  {
    const auto declares = [name](const GraphicsPipelineDesc& pass) { return pass.ps && pass.ps->Declares(name); };
    // ponytail: 描画物ごとにリフレクションを引く。描画物が数千になるならシェーダーのバージョンごとに覚える
    return std::ranges::any_of(list.GetItems(), [&](const DrawItem& item) {
      if (!FilterQueue(item, filter)) {
        return false;
      }
      const ShaderAsset&          shader  = *(filter.overrideMaterial ? filter.overrideMaterial : item.material)->GetShader();
      const GraphicsPipelineDesc* forward = shader.GetPass(ShaderPass::Forward, item.instanceSrv != 0);
      return (forward && declares(*forward)) || std::ranges::any_of(shader.GetExtraForwardPasses(), declares);
    });
  }

  std::optional<int32_t> Renderer::FilterQueue(const DrawItem& item, const DrawFilter& filter)
  {
    if (!filter.nameIds.empty() && std::ranges::find(filter.nameIds, item.nameId) == filter.nameIds.end()) {
      return std::nullopt;
    }
    if (std::ranges::find(filter.excludeNameIds, item.nameId) != filter.excludeNameIds.end()) {
      return std::nullopt;
    }
    if (!filter.maskIds.empty() && std::ranges::find(filter.maskIds, item.maskId) == filter.maskIds.end()) {
      return std::nullopt;
    }
    if (std::ranges::find(filter.excludeMaskIds, item.maskId) != filter.excludeMaskIds.end()) {
      return std::nullopt;
    }
    if (filter.postEffect && item.postEffect != *filter.postEffect) {
      return std::nullopt;
    }
    // 差し替えるときも、描画キューは描画物自身のもので絞り込み・並べる
    int32_t queue = item.material->GetRenderQueue();
    if (item.transparent) {
      queue = (std::max)(queue, ShaderAsset::kQueueTransparent);
    }
    if (queue < filter.minQueue || queue >= filter.maxQueue) {
      return std::nullopt;
    }
    return queue;
  }

  void Renderer::RenderImmediate(const RenderView& view, const std::function<void()>& submit)
  {
    DrawList list;
    DrawList* previous = current_;
    current_ = &list;
    submit();
    current_ = previous;

    RenderList(list, view);
  }

  Renderer::RenderView Renderer::MakeView(const Camera& camera, const Vector2& screenSize)
  {
    const Matrix4x4     viewProjection = camera.GetViewMatrix() * camera.GetProjectionMatrix();
    const ViewConstants constants{
      .viewProjection        = viewProjection,
      .worldPosition         = camera.GetTranslate(),
      .time                  = FrameTimer::GetInstance()->GetGameTime(),
      .viewProjectionInverse = Mat4x4::Inverse(viewProjection),
      .projectionInverse     = Mat4x4::Inverse(camera.GetProjectionMatrix()),
      .screenSize            = screenSize,
    };
    return MakeView(constants);
  }

  Renderer::RenderView Renderer::MakeView(const ViewConstants& constants)
  {
    return { .constants = dx12_->GetUploadAllocator().Push(constants),
             .position  = constants.worldPosition,
             .frustum   = Frustum::FromViewProjection(constants.viewProjection),
             .values    = constants };
  }

  ShaderAsset& Renderer::RegisterShader(const std::string& name)
  {
    std::unique_ptr<ShaderAsset>& slot = shaders_[name];
    if (!slot) {
      slot = std::make_unique<ShaderAsset>(name);
    }
    return *slot;
  }

  void Renderer::SetDefaultModelShader(std::string_view name)
  {
    const auto         toView  = [](const char* text) { return std::string_view(text); };
    const bool         isKnown = std::ranges::find(kModelShaderNames, name, toView) != std::end(kModelShaderNames);
    const ShaderAsset* shader  = isKnown ? FindShader(name) : nullptr;
    if (shader) {
      defaultModelShader_ = *shader;
    }
  }

  void Renderer::OnResize(const Vector2& size)
  {
    screenProjection_ = Mat4x4::MakeOrtho(0.0f, 0.0f, size.x, size.y, 0.0f, 100.0f);
  }

  void Renderer::UnregisterShader(const std::string& name)
  {
    const auto it = shaders_.find(name);
    if (it == shaders_.end()) {
      return;
    }
    unregisteredShaders_.push_back(std::move(it->second));
    shaders_.erase(it);
  }

  const ShaderAsset* Renderer::FindShader(std::string_view name) const
  {
    auto it = shaders_.find(std::string(name));
    return it != shaders_.end() ? it->second.get() : nullptr;
  }

  std::vector<std::string> Renderer::GetShaderNames() const
  {
    std::vector<std::string> names;
    for (const auto& shader : shaders_) {
      names.push_back(shader.first);
    }
    std::ranges::sort(names);
    return names;
  }

  void Renderer::RegisterBuiltinShaders()
  {
    ShaderLibrary& library = dx12_->GetShaderLibrary();

    // ライティング付きのメッシュ
    GraphicsPipelineDesc lit;
    lit.vs = library.Get(L"Object3D.VS.hlsl", ShaderStage::Vertex);
    lit.ps = library.Get(L"Object3d.PS.hlsl", ShaderStage::Pixel);
    lit.vertexLayout = VertexLayout::Mesh;
    lit.renderState.blend = BlendMode::Alpha;

    GraphicsPipelineDesc litInstanced = lit;
    litInstanced.vs = library.Get(L"Object3dInstanced.VS.hlsl", ShaderStage::Vertex);
    litInstanced.ps = library.Get(L"Object3dInstanced.PS.hlsl", ShaderStage::Pixel);

    // 1 枚板のような閉じていないメッシュも影を落とすよう、両面を描く（縞は Shadow.hlsli のバイアスで抑える）。深度だけを書くのでピクセルシェーダーは使わない
    GraphicsPipelineDesc shadowCaster;
    shadowCaster.vs = library.Get(L"ShadowMap.VS.hlsl", ShaderStage::Vertex);
    shadowCaster.vertexLayout = VertexLayout::Position;
    shadowCaster.renderState.cull = CullMode::None;
    shadowCaster.renderState.depthFunc = D3D12_COMPARISON_FUNC_LESS;

    GraphicsPipelineDesc shadowCasterInstanced = shadowCaster;
    shadowCasterInstanced.vs = library.Get(L"ShadowMapInstanced.VS.hlsl", ShaderStage::Vertex);

    ShaderAsset& litShader = RegisterShader("Lit");
    litShader.SetPass(ShaderPass::Forward, lit);
    litShader.SetPass(ShaderPass::Forward, litInstanced, true);
    litShader.SetPass(ShaderPass::ShadowCaster, shadowCaster);
    litShader.SetPass(ShaderPass::ShadowCaster, shadowCasterInstanced, true);
    SetDefaultModelShader("Lit");

    // 金属・粗さの材質。面の色の計算だけが Lit と違う
    GraphicsPipelineDesc pbr = lit;
    pbr.ps = library.Get(L"PBR.PS.hlsl", ShaderStage::Pixel);

    GraphicsPipelineDesc pbrInstanced = litInstanced;
    pbrInstanced.ps = library.Get(ShaderKey{ .file = L"PBR.PS.hlsl", .stage = ShaderStage::Pixel, .defines = { L"INSTANCED" } });

    ShaderAsset& pbrShader = RegisterShader("PBR");
    pbrShader.SetPass(ShaderPass::Forward, pbr);
    pbrShader.SetPass(ShaderPass::Forward, pbrInstanced, true);
    pbrShader.SetPass(ShaderPass::ShadowCaster, shadowCaster);
    pbrShader.SetPass(ShaderPass::ShadowCaster, shadowCasterInstanced, true);

    // 最遠面として描くので深度は書き込まない
    GraphicsPipelineDesc skyBox;
    skyBox.vs = library.Get(L"SkyBox.VS.hlsl", ShaderStage::Vertex);
    skyBox.ps = library.Get(L"SkyBox.PS.hlsl", ShaderStage::Pixel);
    skyBox.vertexLayout = VertexLayout::Position;
    skyBox.renderState.depthWrite = false;

    ShaderAsset& skyBoxShader = RegisterShader("SkyBox");
    skyBoxShader.SetPass(ShaderPass::Forward, skyBox);
    skyBoxShader.SetDefaultQueue(ShaderAsset::kQueueBackground);

    // スクリーン空間の矩形。変換行列にスクリーン射影まで含める
    GraphicsPipelineDesc sprite;
    sprite.vs = library.Get(L"Sprite.VS.hlsl", ShaderStage::Vertex);
    sprite.ps = library.Get(L"Sprite.PS.hlsl", ShaderStage::Pixel);
    sprite.vertexLayout = VertexLayout::Sprite;
    sprite.renderState = { .blend = BlendMode::Alpha, .cull = CullMode::None, .depthTest = false, .depthWrite = false };

    ShaderAsset& spriteShader = RegisterShader("Sprite");
    spriteShader.SetPass(ShaderPass::Forward, sprite);
    spriteShader.SetDefaultQueue(ShaderAsset::kQueueOverlay);

    // 文字。頂点は Sprite と同じで、ピクセルシェーダーが距離場のアトラスから字の縁を作る
    GraphicsPipelineDesc text = sprite;
    text.ps = library.Get(L"Text.PS.hlsl", ShaderStage::Pixel);

    ShaderAsset& textShader = RegisterShader("Text");
    textShader.SetPass(ShaderPass::Forward, text);
    textShader.SetDefaultQueue(ShaderAsset::kQueueOverlay);
  }

  void Renderer::BindGlobals(const RenderView& view)
  {
    CommandContext::ShaderBinder binder = dx12_->GetContext().Graphics();
    binder.BindCBV("gView"_id, view.constants);
    // ponytail: 写していないとき（半透明の段の外・マスクのレイヤー・RenderImmediate）は黒を、深度は白（一番奥）を読む。そこでも要るなら各段で写す
    binder.BindSRV("gOpaqueTexture"_id, opaqueTextureSrv_ != 0 ? opaqueTextureSrv_ : TextureManager::GetInstance()->GetEngineDefaultSRVIndex("black.png"));
    binder.BindSRV("gDepthTexture"_id, depthTextureSrv_ != 0 ? depthTextureSrv_ : TextureManager::GetInstance()->GetEngineDefaultSRVIndex("white.png"));
    (view.light ? view.light : light_.get())->PreDraw();
    skyLight_->Bind();
    // シャドウマップは本編のライトから描いた物なので、自前のライトを持つ視点には渡さない
    ShadowRenderer::GetInstance()->SetShadowForMainPass(view.light == nullptr);
  }

  void Renderer::BindMaterial(const DrawItem& item, const Material& material, CommandContext::ShaderBinder& binder)
  {
    const bool linear = dx12_->GetContext().GetRenderTargetFormats().color != DX12Basic::kColorFormat;

    // マテリアルの定数の写しに描画物の値を重ね、この描画だけの gMaterial として渡す（マテリアル自体は書き換えない）
    const std::span<const uint8_t> constants = material.GetConstantBytes();
    if (!constants.empty()) {
      constants_.assign(constants.begin(), constants.end());
      const GraphicsPipelineDesc* forward = material.GetShader()->GetPass(ShaderPass::Forward, item.instanceSrv != 0);
      if (forward && forward->ps) {
        const std::shared_ptr<const MaterialPropertyLayout> layout = MaterialPropertyLayout::ForShader(*forward->ps);
        if (item.properties) {
          item.properties->Apply(*layout, constants_);
        }
        if (linear) {
          layout->ToLinearColors(constants_);
        }
      }
      const UploadAllocator::Allocation allocation = dx12_->GetUploadAllocator().Allocate(constants_.size());
      std::memcpy(allocation.cpu, constants_.data(), constants_.size());
      binder.BindCBV("gMaterial"_id, allocation.gpu);
    }

    TextureManager* textureManager = TextureManager::GetInstance();
    const auto bindTexture = [&](ShaderParamId id, uint32_t srvIndex) {
      binder.BindSRV(id, linear ? srvIndex : textureManager->ToRawSRV(srvIndex));
    };
    for (const auto& [id, srvIndex] : material.GetTextures()) {
      bindTexture(id, srvIndex);
    }
    // パスで差し替えたマテリアルには、描画物の画像を渡さない
    if (&material == item.material) {
      for (const auto& [id, srvIndex] : item.modelTextures) {
        if (!material.HasTexture(id)) {
          bindTexture(id, srvIndex);
        }
      }
      if (item.textureOverride != 0) {
        bindTexture("gTexture"_id, item.textureOverride);
      }
    }
    if (item.properties) {
      for (const auto& [id, srvIndex] : item.properties->GetTextures()) {
        bindTexture(id, srvIndex);
      }
    }
  }

  void Renderer::DrawItemGeometry(const DrawItem& item, const Material* material)
  {
    CommandContext& context = dx12_->GetContext();
    ID3D12GraphicsCommandList* commandList = context.GetCommandList();
    commandList->IASetVertexBuffers(0, 1, item.vertexBuffer);
    commandList->IASetIndexBuffer(item.indexBuffer);

    CommandContext::ShaderBinder binder = context.Graphics();
    if (item.transform != 0) {
      binder.BindCBV("gTransformationMatrix"_id, item.transform);
    }
    if (item.instanceSrv != 0) {
      binder.BindSRV("gInstanceData"_id, item.instanceSrv);
    }
    if (material) {
      BindMaterial(item, *material, binder);
    }
    context.DrawIndexedInstanced(item.indexCount, item.instanceCount, item.startIndex, 0, 0);
  }

} // namespace Tako
