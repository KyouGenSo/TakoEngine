#include "RenderPipeline.h"

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <string>

#include <json.hpp>

#include "DecalManager.h"
#include "DX12Basic.h"
#include "GPUParticle.h"
#include "LineRenderer.h"
#include "Logger.h"
#include "MaterialLibrary.h"
#include "PostEffectManager.h"
#include "PostProcess.h"
#include "Renderer.h"
#include "SrvManager.h"
#include "WinApp.h"

namespace Tako {

  using json = nlohmann::json;

  namespace {

    const std::filesystem::path kObjectPassPath = "resources/Json/RenderPasses.json";

    template<class T, size_t N>
    T FromName(const char* const (&names)[N], const std::string& name, T fallback)
    {
      for (size_t i = 0; i < N; ++i) {
        if (name == names[i]) {
          return static_cast<T>(i);
        }
      }
      return fallback;
    }

  } // anonymous namespace

  std::unique_ptr<RenderPipeline> RenderPipeline::instance_ = nullptr;

  RenderPipeline* RenderPipeline::GetInstance()
  {
    if (!instance_) {
      instance_ = std::make_unique<RenderPipeline>(Token{});
    }
    return instance_.get();
  }

  void RenderPipeline::Initialize(DX12Basic* dx12)
  {
    dx12_ = dx12;
    graph_.Initialize(dx12_);
    depthSrvIndex_ = SrvManager::GetInstance()->Allocate();
    autoExposure_.Initialize(dx12_);
    texelSplatting_.Initialize(dx12_);
    CreateRenderTargets();
  }

  void RenderPipeline::Finalize()
  {
    ReleaseRenderTargets();
    graph_.Finalize();
    SrvManager::GetInstance()->Free(depthSrvIndex_);
    instance_.reset();
  }

  void RenderPipeline::Render()
  {
    graph_.BeginFrame();

    Renderer*                         renderer   = Renderer::GetInstance();
    PostEffectManager*                postEffect = PostEffectManager::GetInstance();
    const Renderer::RenderView&       view       = renderer->GetMainView();
    const DrawList&                   scene      = renderer->GetSceneList();
    CommandContext&                   context    = dx12_->GetContext();
    GpuResource&                      depth      = dx12_->GetDepthStencilResource();
    const D3D12_CPU_DESCRIPTOR_HANDLE sceneDsv   = dx12_->GetMainDSVHandle();
    const DX12Basic::SceneRenderTarget sceneTarget{ sceneColor_.rtvHandle, sceneDsv, sceneColor_.width, sceneColor_.height, sceneColor_.format };
    const PostEffectFrame frame{ dx12_, &graph_, *renderer->GetCamera(), &depth, depthSrvIndex_, sceneColor_.width, sceneColor_.height, view.constants, true, toneMap_, GetAutoExposureSrv() };
    const Color           sceneClearColor = clearColor_.ToLinear();
    const bool            isPixelArt      = texelSplatting_.BeginFrame();

    // マスク付きのエフェクトが掛かる描画物は、本編の不透明・半透明から外して別に描く
    const std::vector<uint32_t> maskIds = postEffect->GetMaskIds();

    // 手順を 1 つの区間として行う（名前・描画回数・時間が FrameProfiler に残る）
    FrameProfiler& profiler = dx12_->GetProfiler();
    const auto     step     = [&](std::string_view label, const auto& draw) {
      const ProfileScope scope(profiler, label);
      draw();
    };

    //------------------------------ シーン ------------------------------//
    // 影・デカール・パーティクルは途中で描画先や深度の状態を変え、sceneTarget へ戻して抜ける
    context.Transition(sceneColor_.resource, D3D12_RESOURCE_STATE_RENDER_TARGET);
    context.Transition(depth, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    dx12_->BindSceneRenderTarget(sceneTarget);
    ID3D12GraphicsCommandList* commandList = context.GetCommandList();
    commandList->ClearRenderTargetView(sceneColor_.rtvHandle, &sceneClearColor.r, 0, nullptr);
    commandList->ClearDepthStencilView(sceneDsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0, 0, nullptr);

    RunPasses(RenderEvent::BeforeShadow, frame, sceneColor_, sceneDsv);
    step("Shadows", [&] { renderer->RenderShadows(scene); });
    const DrawFilter opaqueFilter{ .maxQueue = ShaderAsset::kQueueTransparent, .excludeNameIds = replacedIds_, .excludeMaskIds = maskIds, .postEffect = true };
    if (isPixelArt) {
      step("Pixel Art", [&] { texelSplatting_.DrawOpaque(frame, opaqueFilter); });
    }
    else {
      step("Opaque", [&] { renderer->RenderList(scene, view, opaqueFilter); });
    }
    RunPasses(RenderEvent::AfterOpaque, frame, sceneColor_, sceneDsv);

    step("Decals", [&] {
      DecalManager::GetInstance()->DrawAll();
#ifdef TAKO_EDITOR
      DecalManager::GetInstance()->DrawAllDebug();
#endif
    });

    //------------------------------ マスク付きの描画物 ------------------------------//
    // maskId ごとに (0,0,0,0) の RT へ描いて（シーンの深度で隠れた部分は描かず、深度は書く）エフェクトを掛け、シーンへ重ねる。
    // 奥の背景はシーンに描いてあるので、エフェクトで描画物の外へ広がった・ずれた所にも背景が正しく出る
    for (const uint32_t& maskId : maskIds) {
      // 画面の UI（Overlay 以上）は UI の段で掛ける。シーンの描画物が使っていない Mask ID（UI だけが使う物など）は、空のレイヤーにエフェクトを流さない
      const DrawFilter maskFilter{ .maxQueue = ShaderAsset::kQueueOverlay, .excludeNameIds = replacedIds_, .maskIds = std::span(&maskId, 1), .postEffect = true };
      if (!renderer->AnyMatches(scene, maskFilter)) {
        continue;
      }
      step(std::format("Mask {}", maskId), [&] {
        RenderTexture& layer = graph_.Acquire(RenderGraph::DescOf(sceneColor_));
        graph_.AddPass({ RenderGraph::Write(layer.resource), RenderGraph::DepthWrite(depth) }, [&] {
          dx12_->BindSceneRenderTarget({ layer.rtvHandle, sceneDsv, layer.width, layer.height, layer.format });
          const float zero[4] = {};
          context.GetCommandList()->ClearRenderTargetView(layer.rtvHandle, zero, 0, nullptr);
          renderer->RenderList(scene, view, maskFilter);
        });
        postEffect->ExecuteMasked(frame, maskId, layer, sceneColor_);
        graph_.Release(layer);
      });
    }
    if (!maskIds.empty()) {
      context.Transition(depth, D3D12_RESOURCE_STATE_DEPTH_WRITE);
      dx12_->BindSceneRenderTarget(sceneTarget);
    }
    RunPasses(RenderEvent::BeforeTransparent, frame, sceneColor_, sceneDsv);

    //------------------------------ 半透明 ------------------------------//
    // 半透明のシェーダーが gOpaqueTexture を宣言していれば、ここまでの画面を写して渡す（URP の Opaque Texture）
    const DrawFilter transparentFilter{ .minQueue = ShaderAsset::kQueueTransparent, .maxQueue = ShaderAsset::kQueueOverlay, .excludeNameIds = replacedIds_,
                                        .excludeMaskIds = maskIds, .postEffect = true };
    RenderTexture* opaqueTexture = nullptr;
    if (renderer->AnyDeclares(scene, transparentFilter, "gOpaqueTexture")) {
      step("Opaque Texture", [&] {
        opaqueTexture = &CopyToTemporary(frame, sceneColor_);
        dx12_->BindSceneRenderTarget(sceneTarget);
      });
      renderer->SetOpaqueTexture(opaqueTexture->srvIndex);
    }
    // gDepthTexture を宣言していれば、不透明までの深度も写して渡す（URP の Depth Texture。深度は半透明の深度テストに使い続けるので、そのままは読めない）
    RenderTexture* depthTexture = nullptr;
    if (renderer->AnyDeclares(scene, transparentFilter, "gDepthTexture")) {
      step("Depth Texture", [&] {
        depthTexture = &CopyDepthToTemporary(frame);
        dx12_->BindSceneRenderTarget(sceneTarget);
      });
      renderer->SetDepthTexture(depthTexture->srvIndex);
    }

    const auto drawTransparent = [&](const Renderer::RenderView& transparentView) {
      step("Transparent", [&] { renderer->RenderList(scene, transparentView, transparentFilter); });
      step("Particles", [&] { GPUParticle::GetInstance()->Draw(); });
    };
    if (isPixelArt && (renderer->AnyMatches(scene, transparentFilter) || GPUParticle::GetInstance()->HasParticles())) {
      step("Low Resolution", [&] { texelSplatting_.DrawLowResolution(frame, drawTransparent); });
    }
    else {
      drawTransparent(view);
    }
    step("Lines", [&] { LineRenderer::GetInstance()->Draw(); });
    RunPasses(RenderEvent::AfterTransparent, frame, sceneColor_, sceneDsv);
    if (opaqueTexture) {
      renderer->SetOpaqueTexture(0);
      graph_.Release(*opaqueTexture);
    }
    if (depthTexture) {
      renderer->SetDepthTexture(0);
      graph_.Release(*depthTexture);
    }

    //------------------------------ ポストエフェクト ------------------------------//
    RunPasses(RenderEvent::BeforePostProcess, frame, sceneColor_, sceneDsv);
    if (autoExposureSettings_.enabled) {
      step("Auto Exposure", [&] { autoExposure_.Update(autoExposureSettings_, sceneColor_); });
    }
    else {
      autoExposure_.Reset();
    }
    // Post Effect をオフにした描画物は、全画面のエフェクトを掛け終えた後、拡大コピーの前にシーンの深度で前後を判定して描く。
    // ponytail: 手前の半透明・パーティクルはその画素で隠れる（Unity の After post-process と同じ）。避けるなら手前の半透明を別の RT にも描いて重ねる
    std::function<void(RenderTexture&)> drawNoPostEffect;
    if (std::ranges::any_of(scene.GetItems(), [](const DrawItem& item) { return !item.postEffect; })) {
      drawNoPostEffect = [&](RenderTexture& target) {
        graph_.AddPass({ RenderGraph::Write(target.resource), RenderGraph::DepthWrite(depth) }, [&] {
          dx12_->BindSceneRenderTarget({ target.rtvHandle, sceneDsv, target.width, target.height, target.format });
          renderer->RenderList(scene, view, { .maxQueue = ShaderAsset::kQueueOverlay, .excludeNameIds = replacedIds_, .postEffect = false });
        });
      };
    }
    step("Post Process", [&] { postEffect->Execute(frame, sceneColor_, final_, drawNoPostEffect); });

    //------------------------------ UI ------------------------------//
    // ここから先の描き先は表示用（sRGB の値）なので、UI はガンマのまま描く（色も画像も値のまま。Renderer が描き先の形式で決める）。
    // 縮小解像度でなければ UI もシーンの深度を使う（縮小中はウィンドウ解像度の専用深度を、差し込んだパスより前にクリアする）
    const D3D12_CPU_DESCRIPTOR_HANDLE uiDsv = dx12_->GetNonEffectDSVHandle();
    context.Transition(final_.resource, D3D12_RESOURCE_STATE_RENDER_TARGET);
    context.Transition(depth, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    dx12_->BindSceneRenderTarget({ final_.rtvHandle, uiDsv, final_.width, final_.height, final_.format });
    if (uiDsv.ptr != sceneDsv.ptr) {
      context.GetCommandList()->ClearDepthStencilView(uiDsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
    }
    RunPasses(RenderEvent::AfterPostProcess, frame, final_, uiDsv);
    RunPasses(RenderEvent::BeforeUI, frame, final_, uiDsv);
    // 同じ Mask ID のエフェクトがある UI は、並び順のまま区間に分け、区間ごとに (0,0,0,0) の RT へ描いてエフェクトを掛けてから、その位置で重ねる（前後の UI との重なり順は変わらない）
    step("UI", [&] {
      const DrawFilter uiFilter{ .minQueue = ShaderAsset::kQueueOverlay };
      // マスク付きのエフェクトも、表示用の色・ウィンドウ解像度で掛ける
      PostEffectFrame uiFrame = frame;
      uiFrame.width  = final_.width;
      uiFrame.height = final_.height;
      uiFrame.linear = false;
      for (const Renderer::MaskRun& run : renderer->GetMaskRuns(scene, view, uiFilter, maskIds)) {
        DrawFilter runFilter = uiFilter;
        runFilter.first = run.first;
        runFilter.count = run.count;
        if (run.maskId == 0) {
          renderer->RenderList(scene, view, runFilter);
          continue;
        }
        const std::string  label = std::format("Mask {}", run.maskId);
        const ProfileScope scope(profiler, label);
        RenderTexture&     layer = graph_.Acquire(RenderGraph::DescOf(final_));
        graph_.AddPass({ RenderGraph::Write(layer.resource), RenderGraph::DepthWrite(depth) }, [&] {
          dx12_->BindSceneRenderTarget({ layer.rtvHandle, uiDsv, layer.width, layer.height, layer.format });
          const float zero[4] = {};
          context.GetCommandList()->ClearRenderTargetView(layer.rtvHandle, zero, 0, nullptr);
          renderer->RenderList(scene, view, runFilter);
        });
        postEffect->ExecuteMasked(uiFrame, run.maskId, layer, final_);
        graph_.Release(layer);
        context.Transition(depth, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        dx12_->BindSceneRenderTarget({ final_.rtvHandle, uiDsv, final_.width, final_.height, final_.format });
      }
    });
    RunPasses(RenderEvent::AfterUI, frame, final_, uiDsv);
  }

  void RenderPipeline::Present(bool copyFinalResult)
  {
    CommandContext& context = dx12_->GetContext();
    context.Transition(final_.resource, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    dx12_->SetSwapChain();
    if (copyFinalResult) {
      context.SetGraphicsPipeline(MakeFullScreenPipeline(dx12_->GetShaderLibrary(), L"NoEffect.PS.hlsl"));
      context.Graphics().BindSRV("gTexture"_id, final_.srvIndex);
      context.DrawInstanced(3, 1, 0, 0);
    }
  }

  void RenderPipeline::OnResize()
  {
    ReleaseRenderTargets();
    CreateRenderTargets();
  }

  uint32_t RenderPipeline::AddRenderPass(RenderEvent event, std::string name, std::function<void()> execute)
  {
    passes_.push_back({ nextPassId_, event, std::move(name), std::move(execute) });
    return nextPassId_++;
  }

  void RenderPipeline::RemoveRenderPass(uint32_t id)
  {
    std::erase_if(passes_, [id](const InjectedPass& pass) { return pass.id == id; });
  }

  void RenderPipeline::LoadObjectPasses()
  {
    std::ifstream ifs(kObjectPassPath);
    if (ifs) {
      ApplyObjectPasses(std::string(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>()));
    }
  }

  bool RenderPipeline::SaveObjectPasses() const
  {
    std::error_code ec;
    std::filesystem::create_directories(kObjectPassPath.parent_path(), ec);
    std::ofstream ofs(kObjectPassPath);
    if (!ofs) {
      Logger::Log("Render passes save failed: %s", kObjectPassPath.string().c_str());
      return false;
    }
    ofs << SerializeObjectPasses() << std::endl;
    return true;
  }

  std::string RenderPipeline::SerializeObjectPasses() const
  {
    json passes = json::array();
    for (const ObjectPassSettings& pass : objectPassSettings_) {
      passes.push_back({
        { "Name",     pass.name },
        { "Event",    kRenderEventNames[static_cast<size_t>(pass.event)] },
        { "Enabled",  pass.enabled },
        { "Queue",    kQueueFilterNames[static_cast<size_t>(pass.queue)] },
        { "Objects",  pass.objects },
        { "Material", pass.material },
        { "Replace",  pass.replace },
      });
    }
    return json{ { "Passes", passes } }.dump(4);
  }

  bool RenderPipeline::ApplyObjectPasses(const std::string& text)
  {
    std::vector<ObjectPassSettings> settings;
    try {
      const json root = json::parse(text);
      for (const json& entry : root.value("Passes", json::array())) {
        ObjectPassSettings& pass = settings.emplace_back();
        pass.name     = entry.value("Name", std::string());
        pass.event    = FromName(kRenderEventNames, entry.value("Event", std::string()), RenderEvent::AfterTransparent);
        pass.enabled  = entry.value("Enabled", true);
        pass.queue    = FromName(kQueueFilterNames, entry.value("Queue", std::string()), QueueFilter::All);
        pass.objects  = entry.value("Objects", std::vector<std::string>{});
        pass.material = entry.value("Material", std::string());
        pass.replace  = entry.value("Replace", false);
      }
    }
    catch (const json::exception& e) {
      Logger::Log("Render passes load failed: %s", e.what());
      return false;
    }
    objectPassSettings_ = std::move(settings);
    RefreshObjectPasses();
    return true;
  }

  void RenderPipeline::RefreshObjectPasses()
  {
    objectPasses_.clear();
    replacedIds_.clear();
    for (const ObjectPassSettings& settings : objectPassSettings_) {
      ObjectPass& pass = objectPasses_.emplace_back();
      if (!settings.material.empty()) {
        pass.material = MaterialLibrary::GetInstance()->Load(settings.material);
      }
      for (const std::string& object : settings.objects) {
        pass.objectIds.push_back(MakeShaderParamId(object));
      }
      // パスが描けるときだけ本来の描画から外す（マテリアルを読めなかったパスは描かないので、消えないよう外さない）
      if (settings.enabled && settings.replace && (settings.material.empty() || pass.material)) {
        replacedIds_.insert(replacedIds_.end(), pass.objectIds.begin(), pass.objectIds.end());
      }
    }
  }

  void RenderPipeline::SetClearColor(const Color& color)
  {
    clearColor_ = color;
    // 作成時と異なる色でクリアするとデバッグレイヤーの警告で止まるため、次フレーム先頭で RT ごと作り直す
    dx12_->RequestRenderTargetRebuild();
  }

  void RenderPipeline::CreateRenderTargets()
  {
    // ポストエフェクトは乗算済み α を受けるので、全画面の入力は α=1 で読ませる（クリア色や不透明ブレンドのシェーダーが書いた α に左右されない）
    sceneColor_.Create(dx12_, dx12_->GetSceneWidth(), dx12_->GetSceneHeight(), DX12Basic::kSceneColorFormat, clearColor_.ToLinear(), true);
    sceneColor_.resource->SetName(L"SceneColor");

    // 最終表示用なので SRV は α=1 固定で読ませ、ImGui 表示での背景透けを防ぐ
    final_.Create(dx12_, WinApp::clientWidth, WinApp::clientHeight, DX12Basic::kColorFormat, Vector4(0.0f, 0.0f, 0.0f, 0.0f), true);
    final_.resource->SetName(L"FinalResult");

    SrvManager::GetInstance()->CreateSRVForTexture2D(depthSrvIndex_, dx12_->GetDepthStencilResource().Get(), DXGI_FORMAT_R32_FLOAT, 1);
  }

  void RenderPipeline::ReleaseRenderTargets()
  {
    sceneColor_.Release();
    final_.Release();
  }

  void RenderPipeline::RunPasses(RenderEvent event, const PostEffectFrame& frame, RenderTexture& target, D3D12_CPU_DESCRIPTOR_HANDLE dsv)
  {
    CommandContext& context  = dx12_->GetContext();
    FrameProfiler&  profiler = dx12_->GetProfiler();
    // 差し込める位置は、中のパスを字下げして見せるための区間（時間は取らない）
    const ProfileScope eventScope(profiler, kRenderEventNames[static_cast<size_t>(event)], true);

    for (const InjectedPass& pass : passes_) {
      if (pass.event == event) {
        const ProfileScope scope(profiler, pass.name);
        pass.execute();
      }
    }

    // オブジェクトパスは本編の視点で、シーンの描画物を描き直す
    Renderer* renderer = Renderer::GetInstance();
    for (size_t i = 0; i < objectPassSettings_.size() && i < objectPasses_.size(); ++i) {
      const ObjectPassSettings& settings = objectPassSettings_[i];
      const ObjectPass&         pass     = objectPasses_[i];
      // マテリアルを読めなかったパスは、各描画物のマテリアルで描き直さないよう飛ばす
      if (!settings.enabled || settings.event != event || (!settings.material.empty() && !pass.material)) {
        continue;
      }
      DrawFilter filter{ .maxQueue = ShaderAsset::kQueueOverlay, .nameIds = pass.objectIds, .overrideMaterial = pass.material.get() };
      if (settings.queue == QueueFilter::Opaque) {
        filter.maxQueue = ShaderAsset::kQueueTransparent;
      }
      else if (settings.queue == QueueFilter::Transparent) {
        filter.minQueue = ShaderAsset::kQueueTransparent;
      }
      const ProfileScope scope(profiler, settings.name);
      renderer->RenderList(renderer->GetSceneList(), renderer->GetMainView(), filter);
    }

    // この位置のポストエフェクトは、ここまでに描いた結果へ掛けて target へ戻す
    PostEffectManager* postEffect = PostEffectManager::GetInstance();
    PostEffectFrame    eventFrame = frame;
    eventFrame.width = target.width;
    eventFrame.height = target.height;
    // ポストエフェクトの段より後は表示用の色に掛ける（UE のトーンマップの後の後処理と同じ）
    eventFrame.linear = target.format != DX12Basic::kColorFormat;
    if (!postEffect->ExecuteAt(eventFrame, event, target)) {
      return;
    }
    context.Transition(dx12_->GetDepthStencilResource(), D3D12_RESOURCE_STATE_DEPTH_WRITE);
    dx12_->BindSceneRenderTarget({ target.rtvHandle, dsv, target.width, target.height, target.format });
  }

} // namespace Tako
