#include "AutoExposure.h"

#include <algorithm>

#include "DX12Basic.h"
#include "FrameTimer.h"
#include "RenderGraph.h"
#include "ShaderLibrary.h"
#include "SrvManager.h"

namespace Tako {

  namespace {

    constexpr uint32_t kBinCount       = 64;                                // AutoExposure.CS.hlsl と同じ
    constexpr uint32_t kGroupPixels    = 32;                                // 1 グループが受け持つ画素の幅（16 スレッドが 1 つおきに読む）
    constexpr uint32_t kExposureStride = sizeof(float) + sizeof(uint32_t);  // AutoExposure.CS.hlsl の Exposure

    /// <summary>
    /// AutoExposure.CS.hlsl の Parameters と一致させること
    /// </summary>
    struct Constants {
      uint32_t width;
      uint32_t height;
      float    minEV;
      float    maxEV;
      float    stepUp;
      float    stepDown;
      uint32_t reset;
      float    padding;
    };

  } // namespace

  AutoExposure::~AutoExposure()
  {
    for (const uint32_t view : { histogramUav_, exposureUav_, exposureSrv_ }) {
      SrvManager::GetInstance()->Free(view);
    }
  }

  void AutoExposure::Initialize(DX12Basic* dx12)
  {
    dx12_ = dx12;
    dx12_->CreateResourceForUAV(histogram_, kBinCount * sizeof(uint32_t));
    dx12_->CreateResourceForUAV(exposure_, kExposureStride);

    SrvManager* srvManager = SrvManager::GetInstance();
    histogramUav_ = srvManager->Allocate();
    srvManager->CreateUAV(histogramUav_, histogram_.Get(), kBinCount, sizeof(uint32_t));
    exposureUav_ = srvManager->Allocate();
    srvManager->CreateUAV(exposureUav_, exposure_.Get(), 1, kExposureStride);
    exposureSrv_ = srvManager->Allocate();
    srvManager->CreateSRVForStructuredBuffer(exposureSrv_, exposure_.Get(), 1, kExposureStride);
  }

  void AutoExposure::Update(const AutoExposureSettings& settings, RenderTexture& sceneColor)
  {
    // ヒットストップや一時停止の間も、目の慣れは進める
    const float     deltaTime = FrameTimer::GetInstance()->GetUnscaledDeltaTime();
    const Constants constants{ .width    = sceneColor.width,
                               .height   = sceneColor.height,
                               .minEV    = settings.minEV,
                               .maxEV    = (std::max)(settings.minEV, settings.maxEV),
                               .stepUp   = settings.speedUp * deltaTime,
                               .stepDown = settings.speedDown * deltaTime,
                               .reset    = isReset_ };
    isReset_ = false;

    CommandContext& context     = dx12_->GetContext();
    ShaderLibrary&  library     = dx12_->GetShaderLibrary();
    const auto      setPipeline = [&](const wchar_t* entry) {
      context.SetComputePipeline({ library.Get(ShaderKey{ .file = L"AutoExposure.CS.hlsl", .stage = ShaderStage::Compute, .entry = entry }) });
      CommandContext::ShaderBinder binder = context.Compute();
      binder.BindConstants("gParam"_id, constants);
      binder.BindUAV("gHistogram"_id, histogramUav_);
      return binder;
    };

    context.Transition(sceneColor.resource, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    context.Transition(histogram_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    context.Transition(exposure_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    setPipeline(L"Measure").BindSRV("gTexture"_id, sceneColor.srvIndex);
    context.Dispatch((sceneColor.width + kGroupPixels - 1) / kGroupPixels, (sceneColor.height + kGroupPixels - 1) / kGroupPixels, 1);
    context.UavBarrier(histogram_);
    setPipeline(L"Adapt").BindUAV("gExposure"_id, exposureUav_);
    context.Dispatch(1, 1, 1);
    context.UavBarrier(histogram_);
    context.Transition(exposure_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  }

} // namespace Tako
