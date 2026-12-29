#include "TexelSplatting.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <numbers>
#include <utility>
#include <vector>

#include "Camera.h"
#include "CubeFace.h"
#include "DX12Basic.h"
#include "DsvManager.h"
#include "FrameTimer.h"
#include "Mat4x4Func.h"
#include "PostProcess.h"
#include "ShaderLibrary.h"
#include "SrvManager.h"

namespace Tako {

  namespace {

    constexpr uint32_t kMinDotResolution = 128;
    constexpr uint32_t kMaxDotResolution = 512;  // Splat の id は x と y が 9 ビットずつ
    constexpr uint32_t kMaxOutlineWidth  = 8;    // 太いほど Build で読む画素が増える
    constexpr uint32_t kThreadGroupSize  = 8;    // TexelSplat.CS.hlsl の Build
    constexpr uint32_t kMaxTiles         = 12;   // 格子点 2 つ × 6 面
    constexpr float    kFadeSeconds      = 0.5f;
    constexpr float    kSpeedSmoothing   = 0.05f;  // カメラの速さを均す秒数
    constexpr float    kMaxDeltaTime     = 0.1f;
    constexpr float    kSwitchMargin     = 0.1f;   // マスの端をこの割合だけ越えるまで切り替えない（端での行き来を防ぐ）
    constexpr float    kJumpSteps        = 2.0f;   // 格子点からこのマス数より離れたら、少しずつではなくすぐ切り替える
    constexpr float    kEyeMargin        = 0.05f;  // 画面に入る面を選ぶときに、画面を広げる割合
    constexpr float    kGridMargin       = 0.5f;   // 格子点はカメラからずれているので、広めに取る

    /// <summary>
    /// TexelSplat.hlsli の TexelSplatParameters と一致させること
    /// </summary>
    struct Constants {
      Vector4  origins[3];
      uint32_t faceMasks[4];
      uint32_t tiles[kMaxTiles];
      uint32_t size;
      uint32_t previousRow;
      uint32_t capacity;
      float    fade;
      float    inverseNear;
      float    inverseRange;
      float    bands;
      float    outline;
      float    highlight;
      uint32_t outlineWidth;
      float    padding[2];
      Vector4  outlineColor;
    };

    constexpr uint32_t kSplatStride = 16;  // TexelSplat.hlsli の Splat

    /// <summary>
    /// 一覧に入る四角形の数。1 つの格子点から画面に入るのは、多くて 2 面分とみなす
    /// </summary>
    // ponytail: 視野角がとても広い（縦に 110 度を超える）と、あふれた分のドットが描かれず、カメラの位置の絵が見える。要るなら面の数を増やす
    uint32_t SplatCapacity(uint32_t size) { return size * size * 4; }

    float MaxComponent(const Vector3& v) { return (std::max)({ std::abs(v.x), std::abs(v.y), std::abs(v.z) }); }

    Vector3 Normal(const Vector4& plane) { return { plane.x, plane.y, plane.z }; }

    /// <summary>
    /// frustum（透視投影）を margin の割合だけ広げた視野に入る、キューブの面のビット。
    /// 面の正方形を、視野の左右上下の面で切り、残る部分があるかを見る
    /// </summary>
    uint32_t FindVisibleFaces(const Frustum& frustum, float margin)
    {
      const Vector3 forward = Normal(frustum.planes[5]);
      uint32_t      faces   = 0;
      for (uint32_t face = 0; face < kCubeFaceCount; ++face) {
        const Matrix4x4      world = MakeWorldFacing({}, kCubeFaceDirections[face]);
        const Vector3        right{ world.m[0][0], world.m[0][1], world.m[0][2] };
        const Vector3        up{ world.m[1][0], world.m[1][1], world.m[1][2] };
        std::vector<Vector2> polygon = { { -1.0f, -1.0f }, { 1.0f, -1.0f }, { 1.0f, 1.0f }, { -1.0f, 1.0f } };
        for (uint32_t i = 0; i < 4 && !polygon.empty(); ++i) {
          const Vector3 side   = Normal(frustum.planes[i]);
          const Vector3 normal = side + forward * (margin * side.Dot(forward));
          const auto    inside = [&](const Vector2& p) { return normal.Dot(kCubeFaceDirections[face] + right * p.x + up * p.y); };

          std::vector<Vector2> clipped;
          for (size_t p = 0; p < polygon.size(); ++p) {
            const Vector2& a     = polygon[p];
            const Vector2& b     = polygon[(p + 1) % polygon.size()];
            const float    sideA = inside(a);
            const float    sideB = inside(b);
            if (sideA >= 0.0f) {
              clipped.push_back(a);
            }
            if ((sideA >= 0.0f) != (sideB >= 0.0f)) {
              clipped.push_back(a + (b - a) * (sideA / (sideA - sideB)));
            }
          }
          polygon = std::move(clipped);
        }
        faces |= polygon.empty() ? 0u : 1u << face;
      }
      return faces;
    }

  } // namespace

  void TexelProbeGrid::Update(const Vector3& eye, float deltaTime, float step)
  {
    const auto nearestOrigin = [&] {
      const auto center = [step](float value) { return (std::floor(value / step) + 0.5f) * step; };
      return Vector3{ center(eye.x), center(eye.y), center(eye.z) };
    };

    hasSwitched = false;
    if (!isStarted || MaxComponent(eye - origin) > step * kJumpSteps) {
      origin      = nearestOrigin();
      fade        = 1.0f;
      hasSwitched = true;
      isStarted   = true;
      speed_      = 0.0f;
      lastEye_    = eye;
      return;
    }

    const float time = (std::min)(deltaTime, kMaxDeltaTime);
    if (time > 0.0f) {
      speed_ = std::lerp((eye - lastEye_).Length() / time, speed_, std::exp(-time / kSpeedSmoothing));
    }
    lastEye_ = eye;

    // 次のマスへ着く前に終わるよう、速く動いている間は速く切り替える。途中では次の切り替えを始めない
    if (IsFading()) {
      fade = (std::min)(fade + (std::max)(1.0f / kFadeSeconds, speed_ / step) * time, 1.0f);
    }
    else if (MaxComponent(eye - origin) > step * (0.5f + kSwitchMargin)) {
      previousOrigin = std::exchange(origin, nearestOrigin());
      fade           = 0.0f;
      hasSwitched    = true;
    }
  }

  TexelSplatting::~TexelSplatting()
  {
    atlasColor_.Release();
    for (const uint32_t view : { atlasDepthSrv_, splatsUav_, splatsSrv_, drawArgumentsUav_ }) {
      SrvManager::GetInstance()->Free(view);
    }
    for (const uint32_t view : { atlasDepthDsv_, lowDepthDsv_ }) {
      DsvManager::GetInstance()->Free(view);
    }
  }

  void TexelSplatting::Request(const PixelArtSettings& settings)
  {
    requested_                = settings;
    requested_->dotResolution = std::clamp(settings.dotResolution, kMinDotResolution, kMaxDotResolution);
    requested_->colorBands    = (std::max)(settings.colorBands, 2u);
    requested_->outlineWidth  = (std::min)(settings.outlineWidth, kMaxOutlineWidth);
    requested_->gridStep      = (std::max)(settings.gridStep, 0.1f);
  }

  bool TexelSplatting::BeginFrame()
  {
    if (!requested_) {
      // 次に使うとき、古い格子点から切り替えない
      grid_.isStarted = false;
      return false;
    }
    settings_ = *std::exchange(requested_, std::nullopt);
    EnsureResources();
    return true;
  }

  void TexelSplatting::EnsureResources()
  {
    if (size_ == settings_.dotResolution) {
      return;
    }
    size_           = settings_.dotResolution;
    grid_.isStarted = false;

    SrvManager* srvManager = SrvManager::GetInstance();
    DsvManager* dsvManager = DsvManager::GetInstance();
    if (atlasDepthSrv_ == SrvManager::kInvalidIndex) {
      atlasDepthDsv_    = dsvManager->Allocate();
      atlasDepthSrv_    = srvManager->Allocate();
      splatsUav_        = srvManager->Allocate();
      splatsSrv_        = srvManager->Allocate();
      drawArgumentsUav_ = srvManager->Allocate();
      dx12_->CreateResourceForUAV(drawArguments_, sizeof(D3D12_DRAW_ARGUMENTS));
      srvManager->CreateUAV(drawArgumentsUav_, drawArguments_.Get(), sizeof(D3D12_DRAW_ARGUMENTS) / sizeof(uint32_t), sizeof(uint32_t));

      // 半透明の物が出たとき・カメラが動いたときに初めて使うシェーダー。その瞬間にコンパイルすると画面が止まるので、ここで済ませる
      ShaderLibrary& library = dx12_->GetShaderLibrary();
      library.Get(L"TexelSplatDepth.PS.hlsl", ShaderStage::Pixel);
      library.Get(L"PixelUpscale.PS.hlsl", ShaderStage::Pixel);
      library.Get(ShaderKey{ .file = L"TexelSplat.PS.hlsl", .stage = ShaderStage::Pixel, .defines = { L"FADE" } });
    }

    // 前のフレームの GPU の処理は終わっているので、古い物はその場で消してよい
    const uint32_t width  = size_ * kCubeFaceCount;
    const uint32_t height = size_ * kRowCount;
    atlasColor_.Create(dx12_, width, height, DX12Basic::kSceneColorFormat, Color(0.0f, 0.0f, 0.0f, 0.0f));
    atlasColor_.resource->SetName(L"TexelSplatColor");
    atlasDepth_ = dx12_->MakeDepthBuffer(width, height);
    atlasDepth_->SetName(L"TexelSplatDepth");
    dsvManager->CreateDSV(atlasDepthDsv_, atlasDepth_.Get(), DX12Basic::kDepthFormat);
    srvManager->CreateSRVForTexture2D(atlasDepthSrv_, atlasDepth_.Get(), DXGI_FORMAT_R32_FLOAT, 1);

    dx12_->CreateResourceForUAV(splats_, SplatCapacity(size_) * kSplatStride);
    splats_->SetName(L"TexelSplats");
    srvManager->CreateUAV(splatsUav_, splats_.Get(), SplatCapacity(size_), kSplatStride);
    srvManager->CreateSRVForStructuredBuffer(splatsSrv_, splats_.Get(), SplatCapacity(size_), kSplatStride);
  }

  void TexelSplatting::DrawFaces(uint32_t row, uint32_t faces, const PostEffectFrame& frame, const DrawFilter& filter)
  {
    Renderer*                         renderer    = Renderer::GetInstance();
    const Renderer::RenderView&       mainView    = renderer->GetMainView();
    const Vector3&                    origin      = probes_[row].origin;
    const Matrix4x4                   projection  = Mat4x4::MakePerspective(std::numbers::pi_v<float> * 0.5f, 1.0f, frame.camera->GetNearClip(), frame.camera->GetFarClip());
    ID3D12GraphicsCommandList*        commandList = dx12_->GetContext().GetCommandList();
    const D3D12_CPU_DESCRIPTOR_HANDLE dsv         = DsvManager::GetInstance()->GetCpuHandle(atlasDepthDsv_);

    // カメラに写らない物は、面に写っても描かない（奥の物を隠さないので、画面に入る所はむしろ正しくなる）
    DrawFilter faceFilter = filter;
    faceFilter.within     = &mainView.frustum;
    for (uint32_t face = 0; face < kCubeFaceCount; ++face) {
      if ((faces >> face & 1) == 0) {
        continue;
      }
      const D3D12_RECT     rect{ static_cast<LONG>(face * size_), static_cast<LONG>(row * size_), static_cast<LONG>((face + 1) * size_), static_cast<LONG>((row + 1) * size_) };
      const D3D12_VIEWPORT viewport{ static_cast<float>(rect.left), static_cast<float>(rect.top), static_cast<float>(size_), static_cast<float>(size_), 0.0f, 1.0f };
      const float          clearColor[4] = {};
      commandList->ClearRenderTargetView(atlasColor_.rtvHandle, clearColor, 1, &rect);
      commandList->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 1, &rect);
      commandList->RSSetViewports(1, &viewport);
      commandList->RSSetScissorRects(1, &rect);

      const Matrix4x4         viewProjection = Mat4x4::Inverse(MakeWorldFacing(origin, kCubeFaceDirections[face])) * projection;
      Renderer::ViewConstants values         = mainView.values;
      values.viewProjection                  = viewProjection;
      values.worldPosition                   = origin;
      values.viewProjectionInverse           = Mat4x4::Inverse(viewProjection);
      values.projectionInverse               = Mat4x4::Inverse(projection);
      values.screenSize                      = { static_cast<float>(size_), static_cast<float>(size_) };
      renderer->RenderList(renderer->GetSceneList(), renderer->MakeView(values), faceFilter);
    }
  }

  CommandContext::ShaderBinder TexelSplatting::BindProbes(CommandContext::ShaderBinder binder) const
  {
    binder.BindCBV("gTexelSplat"_id, constants_);
    binder.BindCBV("gView"_id, Renderer::GetInstance()->GetMainView().constants);
    binder.BindSRV("gProbeColor"_id, atlasColor_.srvIndex);
    binder.BindSRV("gProbeDepth"_id, atlasDepthSrv_);
    return binder;
  }

  void TexelSplatting::DrawOpaque(const PostEffectFrame& frame, const DrawFilter& filter)
  {
    CommandContext&             context  = dx12_->GetContext();
    ShaderLibrary&              library  = dx12_->GetShaderLibrary();
    FrameProfiler&              profiler = dx12_->GetProfiler();
    const Renderer::RenderView& view     = Renderer::GetInstance()->GetMainView();

    //------------------------------ 格子点を選ぶ ------------------------------//
    grid_.Update(view.position, FrameTimer::GetInstance()->GetUnscaledDeltaTime(), settings_.gridStep);
    ++fadeFrame_;
    if (grid_.hasSwitched) {
      // 前の格子点の絵は、行を入れ替えて使い続ける
      currentRow_          = kRowCount - currentRow_;
      probes_[currentRow_] = { grid_.origin, 0 };
      fadeFrame_           = 0;
    }
    const uint32_t previousRow = grid_.IsFading() ? kRowCount - currentRow_ : 0;
    probes_[0]                 = { view.position, 0 };

    //------------------------------ キューブの面へ描く ------------------------------//
    {
      const ProfileScope scope(profiler, "Probes");
      context.Transition(atlasColor_.resource, D3D12_RESOURCE_STATE_RENDER_TARGET);
      context.Transition(atlasDepth_, D3D12_RESOURCE_STATE_DEPTH_WRITE);
      const D3D12_CPU_DESCRIPTOR_HANDLE dsv = DsvManager::GetInstance()->GetCpuHandle(atlasDepthDsv_);
      context.SetRenderTarget(&atlasColor_.rtvHandle, atlasColor_.format, &dsv, DX12Basic::kDepthFormat);

      const uint32_t eyeFaces  = FindVisibleFaces(view.frustum, kEyeMargin);
      const uint32_t gridFaces = FindVisibleFaces(view.frustum, kGridMargin);
      for (uint32_t row = 0; row < kRowCount; ++row) {
        const bool isGrid = row != 0;
        if (isGrid && row != currentRow_ && row != previousRow) {
          probes_[row].faces = 0;
          continue;
        }
        // 切り替え中は、今と前の格子点を 1 フレームおきに描き直す。画面に入ったばかりの面は、番を待たずに描く
        const uint32_t needed   = isGrid ? gridFaces : eyeFaces;
        const bool     isMyTurn = !isGrid || previousRow == 0 || (fadeFrame_ % 2 == 0) == (row == currentRow_);
        DrawFaces(row, isMyTurn ? needed : needed & ~probes_[row].faces, frame, filter);
        probes_[row].faces = needed;
      }
    }

    //------------------------------ ドットの一覧を作る ------------------------------//
    const float nearClip = frame.camera->GetNearClip();
    const float farClip  = frame.camera->GetFarClip();
    Constants   constants{};
    uint32_t    tileCount = 0;
    for (uint32_t row = 0; row < kRowCount; ++row) {
      const Vector3& origin    = probes_[row].origin;
      constants.origins[row]   = { origin.x, origin.y, origin.z, 0.0f };
      constants.faceMasks[row] = probes_[row].faces;
      for (uint32_t face = 0; row != 0 && face < kCubeFaceCount; ++face) {
        if (probes_[row].faces >> face & 1) {
          constants.tiles[tileCount++] = row * kCubeFaceCount + face;
        }
      }
    }
    constants.size         = size_;
    constants.previousRow  = previousRow;
    constants.capacity     = SplatCapacity(size_);
    constants.fade         = grid_.fade;
    constants.inverseNear  = 1.0f / nearClip;
    constants.inverseRange = 1.0f / nearClip - 1.0f / farClip;
    constants.bands        = static_cast<float>(settings_.colorBands);
    constants.outline      = settings_.outlineStrength;
    constants.highlight    = settings_.highlightStrength;
    constants.outlineWidth = settings_.outlineWidth;
    constants.outlineColor = settings_.outlineColor.ToLinear();
    constants_             = dx12_->GetUploadAllocator().Push(constants);

    context.Transition(atlasColor_.resource, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    context.Transition(atlasDepth_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    {
      const ProfileScope scope(profiler, "Build Dots");
      context.Transition(splats_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      context.Transition(drawArguments_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      const auto dispatch = [&](const wchar_t* entry, uint32_t groups, uint32_t slices) {
        context.SetComputePipeline({ library.Get(ShaderKey{ .file = L"TexelSplat.CS.hlsl", .stage = ShaderStage::Compute, .entry = entry }) });
        CommandContext::ShaderBinder binder = BindProbes(context.Compute());
        binder.BindUAV("gSplats"_id, splatsUav_);
        binder.BindUAV("gDrawArguments"_id, drawArgumentsUav_);
        context.Dispatch(groups, groups, slices);
        context.UavBarrier(drawArguments_);
      };
      dispatch(L"Reset", 1, 1);
      dispatch(L"Build", (size_ + kThreadGroupSize - 1) / kThreadGroupSize, tileCount);
      context.Transition(splats_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      context.Transition(drawArguments_, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    }

    //------------------------------ 画面へ描く ------------------------------//
    dx12_->RestoreSceneRenderTarget();
    {
      const ProfileScope   scope(profiler, "Eye Fill");
      GraphicsPipelineDesc pipeline   = MakeFullScreenPipeline(library, L"TexelSplatEye.PS.hlsl");
      pipeline.renderState.depthTest  = true;
      pipeline.renderState.depthWrite = true;
      context.SetGraphicsPipeline(pipeline);
      BindProbes(context.Graphics());
      DrawFullScreen(frame);
    }
    {
      const ProfileScope scope(profiler, "Dots");
      ShaderKey          ps{ .file = L"TexelSplat.PS.hlsl", .stage = ShaderStage::Pixel };
      if (grid_.IsFading()) {
        ps.defines.push_back(L"FADE");
      }
      GraphicsPipelineDesc pipeline;
      pipeline.vs               = library.Get(L"TexelSplat.VS.hlsl", ShaderStage::Vertex);
      pipeline.ps               = library.Get(ps);
      pipeline.renderState.cull = CullMode::None;
      context.SetGraphicsPipeline(pipeline);
      BindProbes(context.Graphics()).BindSRV("gSplats"_id, splatsSrv_);
      context.DrawInstancedIndirect(drawArguments_, 0);
    }
  }

  void TexelSplatting::DrawLowResolution(const PostEffectFrame& frame, const std::function<void(const Renderer::RenderView&)>& draw)
  {
    CommandContext&             context  = dx12_->GetContext();
    ShaderLibrary&              library  = dx12_->GetShaderLibrary();
    Renderer*                   renderer = Renderer::GetInstance();
    const Renderer::RenderView& mainView = renderer->GetMainView();

    // 画面の真ん中のドットは、高さ / (1 面の画素数 × tan(縦の視野角 / 2)) 画素になる。整数倍にして、どの画素も同じ大きさで拡大する
    const float     dotPixels = static_cast<float>(frame.height) / (static_cast<float>(size_) * mainView.values.projectionInverse.m[1][1]);
    const uint32_t  scale     = static_cast<uint32_t>((std::max)(std::lround(dotPixels), 1l));
    const uint32_t  width     = (frame.width + scale - 1) / scale;
    const uint32_t  height    = (frame.height + scale - 1) / scale;
    const Vector2   screenSize{ static_cast<float>(frame.width) / static_cast<float>(scale), static_cast<float>(frame.height) / static_cast<float>(scale) };
    if (lowWidth_ != width || lowHeight_ != height) {
      lowWidth_  = width;
      lowHeight_ = height;
      lowDepth_  = dx12_->MakeDepthBuffer(width, height);
      lowDepth_->SetName(L"TexelSplatLowDepth");
      if (lowDepthDsv_ == DsvManager::kInvalidIndex) {
        lowDepthDsv_ = DsvManager::GetInstance()->Allocate();
      }
      DsvManager::GetInstance()->CreateDSV(lowDepthDsv_, lowDepth_.Get(), DX12Basic::kDepthFormat);
    }
    const D3D12_CPU_DESCRIPTOR_HANDLE dsv         = DsvManager::GetInstance()->GetCpuHandle(lowDepthDsv_);
    const auto                        setViewport = [&](float viewportWidth, float viewportHeight) {
      const D3D12_VIEWPORT       viewport{ 0.0f, 0.0f, viewportWidth, viewportHeight, 0.0f, 1.0f };
      const D3D12_RECT           scissor{ 0, 0, static_cast<LONG>(width), static_cast<LONG>(height) };
      ID3D12GraphicsCommandList* commandList = context.GetCommandList();
      commandList->RSSetViewports(1, &viewport);
      commandList->RSSetScissorRects(1, &scissor);
    };

    //------------------------------ 深度を作る ------------------------------//
    context.Transition(*frame.depth, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    context.Transition(lowDepth_, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    context.SetRenderTarget(nullptr, DXGI_FORMAT_UNKNOWN, &dsv, DX12Basic::kDepthFormat);
    setViewport(static_cast<float>(width), static_cast<float>(height));
    GraphicsPipelineDesc depthPipeline   = MakeFullScreenPipeline(library, L"TexelSplatDepth.PS.hlsl");
    depthPipeline.renderState.depthTest  = true;
    depthPipeline.renderState.depthWrite = true;
    depthPipeline.renderState.depthFunc  = D3D12_COMPARISON_FUNC_ALWAYS;
    context.SetGraphicsPipeline(depthPipeline);
    CommandContext::ShaderBinder depthBinder = BindProbes(context.Graphics());
    depthBinder.BindConstants("gParam"_id, scale);
    depthBinder.BindSRV("gSceneDepth"_id, frame.depthSrv);
    DrawFullScreen(frame);

    //------------------------------ 描く ------------------------------//
    RenderTexture& layer         = frame.graph->Acquire({ width, height, DX12Basic::kSceneColorFormat });
    const float    clearColor[4] = {};
    context.Transition(*frame.depth, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    context.Transition(layer.resource, D3D12_RESOURCE_STATE_RENDER_TARGET);
    context.GetCommandList()->ClearRenderTargetView(layer.rtvHandle, clearColor, 0, nullptr);
    context.SetRenderTarget(&layer.rtvHandle, layer.format, &dsv, DX12Basic::kDepthFormat, true);
    // 割り切れない端数も残して、拡大したときに位置がずれないようにする
    setViewport(screenSize.x, screenSize.y);
    Renderer::ViewConstants values = mainView.values;
    values.screenSize              = screenSize;
    draw(renderer->MakeView(values));

    //------------------------------ 拡大して重ねる ------------------------------//
    context.Transition(layer.resource, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    dx12_->RestoreSceneRenderTarget();
    GraphicsPipelineDesc upscalePipeline = MakeFullScreenPipeline(library, L"PixelUpscale.PS.hlsl");
    upscalePipeline.renderState.blend    = BlendMode::Premultiplied;
    context.SetGraphicsPipeline(upscalePipeline);
    CommandContext::ShaderBinder binder = context.Graphics();
    binder.BindConstants("gParam"_id, scale);
    binder.BindSRV("gTexture"_id, layer.srvIndex);
    DrawFullScreen(frame);
    frame.graph->Release(layer);
  }

#ifdef _DEBUG
  void RunTexelSplattingSelfTest()
  {
    const auto isNear = [](const Vector3& a, const Vector3& b) { return (a - b).Length() < 1e-4f; };

    //------------------------------ 格子点 ------------------------------//
    constexpr float kStep  = 1.0f;
    constexpr float kFrame = 0.1f;
    TexelProbeGrid  grid;
    grid.Update({ 0.2f, 1.7f, -0.1f }, kFrame, kStep);
    assert(grid.hasSwitched && !grid.IsFading() && isNear(grid.origin, { 0.5f, 1.5f, -0.5f }));

    // マスの端を少し越えただけでは切り替えない
    grid.Update({ 1.05f, 1.7f, -0.1f }, kFrame, kStep);
    assert(!grid.hasSwitched && isNear(grid.origin, { 0.5f, 1.5f, -0.5f }));

    grid.Update({ 1.15f, 1.7f, -0.1f }, kFrame, kStep);
    assert(grid.hasSwitched && grid.fade == 0.0f && isNear(grid.origin, { 1.5f, 1.5f, -0.5f }) && isNear(grid.previousOrigin, { 0.5f, 1.5f, -0.5f }));

    // 切り替えの途中で戻っても、終わるまで次を始めない
    float time = 0.0f;
    while (grid.IsFading()) {
      grid.Update({ 0.5f, 1.7f, -0.1f }, kFrame, kStep);
      assert(!grid.hasSwitched);
      time += kFrame;
    }
    assert(time <= kFadeSeconds + kFrame);
    grid.Update({ 0.5f, 1.7f, -0.1f }, kFrame, kStep);
    assert(grid.hasSwitched && isNear(grid.origin, { 0.5f, 1.5f, -0.5f }));

    // 遠くへ移ったら、切り替えの途中でもすぐ合わせる
    grid.Update({ 10.2f, 1.7f, -0.1f }, kFrame, kStep);
    assert(grid.hasSwitched && !grid.IsFading() && isNear(grid.origin, { 10.5f, 1.5f, -0.5f }));

    //------------------------------ キューブの面 ------------------------------//
    // CubeFace.hlsli の CubeDirection の、p.x と p.y に掛かる向き
    constexpr Vector3 kRights[] = { { 0.0f, 0.0f, -1.0f }, { 0.0f, 0.0f, 1.0f }, { 1.0f, 0.0f, 0.0f }, { 1.0f, 0.0f, 0.0f }, { 1.0f, 0.0f, 0.0f }, { -1.0f, 0.0f, 0.0f } };
    constexpr Vector3 kUps[]    = { { 0.0f, 1.0f, 0.0f }, { 0.0f, 1.0f, 0.0f }, { 0.0f, 0.0f, -1.0f }, { 0.0f, 0.0f, 1.0f }, { 0.0f, 1.0f, 0.0f }, { 0.0f, 1.0f, 0.0f } };
    const Matrix4x4   projection = Mat4x4::MakePerspective(std::numbers::pi_v<float> / 3.0f, 1.0f, 0.1f, 100.0f);
    for (uint32_t face = 0; face < kCubeFaceCount; ++face) {
      const Matrix4x4 world = MakeWorldFacing({}, kCubeFaceDirections[face]);
      assert(isNear({ world.m[0][0], world.m[0][1], world.m[0][2] }, kRights[face]));
      assert(isNear({ world.m[1][0], world.m[1][1], world.m[1][2] }, kUps[face]));

      // 縦横 60 度の視野は、向いている面だけに収まる
      const Frustum frustum = Frustum::FromViewProjection(Mat4x4::Inverse(world) * projection);
      assert(FindVisibleFaces(frustum, kEyeMargin) == 1u << face);
    }

    // 2 つの面の境目を向くと、両方が要る
    const Matrix4x4 diagonal = MakeWorldFacing({}, Vector3{ 1.0f, 0.0f, 1.0f }.Normalize());
    assert(FindVisibleFaces(Frustum::FromViewProjection(Mat4x4::Inverse(diagonal) * projection), kEyeMargin) == ((1u << 0) | (1u << 4)));
  }
#endif

} // namespace Tako
