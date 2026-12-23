#include "SkyLight.h"

#include <array>
#include <bit>
#include <cassert>
#include <cmath>

#include "DX12Basic.h"
#include "Mat4x4Func.h"
#include "ShaderLibrary.h"
#include "SrvManager.h"
#include "TextureManager.h"

namespace Tako {

  namespace {

    constexpr DXGI_FORMAT kSkyFormat       = DXGI_FORMAT_R16G16B16A16_FLOAT;
    constexpr DXGI_FORMAT kLutFormat       = DXGI_FORMAT_R16G16_FLOAT;
    constexpr uint32_t    kFaceCount       = 6;
    constexpr uint32_t    kSpecularSize    = 128;  // UE の Sky Light の既定と同じ
    constexpr uint32_t    kSpecularLevels  = 5;    // 一番粗い段が 8x8
    constexpr uint32_t    kDiffuseSize     = 32;
    constexpr uint32_t    kLutSize         = 128;
    constexpr uint32_t    kThreadGroupSize = 8;    // SkyLight.CS.hlsl の numthreads

    /// <summary>
    /// 反射用の画像の段に入れる粗さ（SkyLight.hlsli の SampleSkySpecular の逆）。滑らかな側ほど細かく刻む
    /// </summary>
    float LevelToRoughness(uint32_t level)
    {
      return 1.0f - std::sqrt(1.0f - static_cast<float>(level) / (kSpecularLevels - 1));
    }

    /// <summary>
    /// 計算シェーダーで書く size x size の画像を、ピクセルシェーダーで読む状態で作る
    /// </summary>
    GpuResource MakeTexture(ID3D12Device* device, DXGI_FORMAT format, uint32_t size, uint32_t slices, uint32_t mipLevels)
    {
      D3D12_RESOURCE_DESC desc{};
      desc.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
      desc.Width            = size;
      desc.Height           = size;
      desc.DepthOrArraySize = static_cast<UINT16>(slices);
      desc.MipLevels        = static_cast<UINT16>(mipLevels);
      desc.Format           = format;
      desc.SampleDesc.Count = 1;
      desc.Flags            = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

      D3D12_HEAP_PROPERTIES heapProperties{};
      heapProperties.Type = D3D12_HEAP_TYPE_DEFAULT;

      GpuResource texture;
      texture.state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
      [[maybe_unused]] const HRESULT hr = device->CreateCommittedResource(&heapProperties, D3D12_HEAP_FLAG_NONE, &desc, texture.state, nullptr, IID_PPV_ARGS(&texture.resource));
      assert(SUCCEEDED(hr));
      return texture;
    }

  } // namespace

  SkyLight::~SkyLight()
  {
    for (const uint32_t view : frameViews_) {
      SrvManager::GetInstance()->Free(view);
    }
    SrvManager::GetInstance()->Free(specularMapSrv_);
    SrvManager::GetInstance()->Free(diffuseMapSrv_);
    SrvManager::GetInstance()->Free(brdfLutSrv_);
  }

  void SkyLight::BeginFrame()
  {
    constants_.intensity = 0.0f;
    for (const uint32_t view : frameViews_) {
      SrvManager::GetInstance()->Free(view);
    }
    frameViews_.clear();
  }

  void SkyLight::SetSky(uint32_t cubemap, const Vector3& rotate, float intensity)
  {
    cubemap_   = cubemap;
    constants_ = { .worldToSky = Mat4x4::Transpose(Mat4x4::MakeRotateXYZ(rotate)), .intensity = intensity, .maxMip = static_cast<float>(kSpecularLevels - 1) };
  }

  void SkyLight::Bind()
  {
    CommandContext::ShaderBinder binder = dx12_->GetContext().Graphics();
    if (!binder.Uses("SkyLightConstants"_id) && !binder.Uses("gBrdfLut"_id)) {
      return;
    }
    if (!brdfLut_) {
      CreateTextures();
    }
    if (constants_.intensity > 0.0f) {
      const uint32_t version = TextureManager::GetInstance()->GetVersion(cubemap_);
      if (cubemap_ != bakedCubemap_ || version != bakedVersion_) {
        BakeSky();
        bakedCubemap_ = cubemap_;
        bakedVersion_ = version;
      }
    }
    binder.BindConstants("SkyLightConstants"_id, constants_);
    binder.BindSRV("gSkySpecularMap"_id, specularMapSrv_);
    binder.BindSRV("gSkyDiffuseMap"_id, diffuseMapSrv_);
    binder.BindSRV("gBrdfLut"_id, brdfLutSrv_);
  }

  void SkyLight::CreateTextures()
  {
    ID3D12Device* device = dx12_->GetDevice();
    specularMap_ = MakeTexture(device, kSkyFormat, kSpecularSize, kFaceCount, kSpecularLevels);
    diffuseMap_  = MakeTexture(device, kSkyFormat, kDiffuseSize, kFaceCount, 1);
    brdfLut_     = MakeTexture(device, kLutFormat, kLutSize, 1, 1);

    SrvManager* srvManager = SrvManager::GetInstance();
    specularMapSrv_ = srvManager->Allocate();
    srvManager->CreateSRVForCubeMap(specularMapSrv_, specularMap_.Get(), kSkyFormat, kSpecularLevels);
    diffuseMapSrv_ = srvManager->Allocate();
    srvManager->CreateSRVForCubeMap(diffuseMapSrv_, diffuseMap_.Get(), kSkyFormat, 1);
    brdfLutSrv_ = srvManager->Allocate();
    srvManager->CreateSRVForTexture2D(brdfLutSrv_, brdfLut_.Get(), kLutFormat, 1);

    CommandContext& context = dx12_->GetContext();
    context.Transition(brdfLut_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Dispatch(L"IntegrateBrdf", 0, MakeOutputView(brdfLut_, 0), kLutSize, 1);
    context.Transition(brdfLut_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  }

  void SkyLight::BakeSky()
  {
    CommandContext& context = dx12_->GetContext();

    // 空を 128x128 から 1x1 まで半分ずつ縮める。ぼかすときは、広く集める所ほど小さい段を読む
    constexpr uint32_t kChainLevels = std::bit_width(kSpecularSize);
    GpuResource        chain        = MakeTexture(dx12_->GetDevice(), kSkyFormat, kSpecularSize, kFaceCount, kChainLevels);
    context.Transition(chain, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    uint32_t source = cubemap_;
    for (uint32_t level = 0; level < kChainLevels; ++level) {
      Dispatch(L"Downsample", source, MakeOutputView(chain, level), kSpecularSize >> level, kFaceCount);

      // 次の段を書きながら読むので、書き終えた段だけを読める状態にする（CommandContext::Transition は全部の段をまとめて変える）
      std::array<D3D12_RESOURCE_BARRIER, kFaceCount> barriers{};
      for (uint32_t face = 0; face < kFaceCount; ++face) {
        barriers[face].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barriers[face].Transition.pResource   = chain.Get();
        barriers[face].Transition.Subresource = level + face * kChainLevels;
        barriers[face].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        barriers[face].Transition.StateAfter  = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
      }
      context.GetCommandList()->ResourceBarrier(kFaceCount, barriers.data());
      source = MakeCubeView(chain, level, 1);
    }

    context.Transition(specularMap_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    context.Transition(diffuseMap_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    source = MakeCubeView(chain, 0, kChainLevels);
    // 段 0 は粗さ 0（鏡）なので、ぼかさずに写す
    Dispatch(L"Downsample", source, MakeOutputView(specularMap_, 0), kSpecularSize, kFaceCount);
    for (uint32_t level = 1; level < kSpecularLevels; ++level) {
      Dispatch(L"FilterSpecular", source, MakeOutputView(specularMap_, level), kSpecularSize >> level, kFaceCount, LevelToRoughness(level));
    }
    Dispatch(L"FilterDiffuse", source, MakeOutputView(diffuseMap_, 0), kDiffuseSize, kFaceCount);
    context.Transition(specularMap_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    context.Transition(diffuseMap_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    dx12_->ReleaseAfterFrame(chain.resource);
  }

  void SkyLight::Dispatch(const wchar_t* entry, uint32_t source, uint32_t output, uint32_t size, uint32_t slices, float roughness)
  {
    CommandContext& context = dx12_->GetContext();
    context.SetComputePipeline({ dx12_->GetShaderLibrary().Get(ShaderKey{ .file = L"SkyLight.CS.hlsl", .stage = ShaderStage::Compute, .entry = entry }) });
    CommandContext::ShaderBinder binder = context.Compute();
    binder.BindConstants("gParam"_id, roughness);
    binder.BindSRV("gSource"_id, source);
    binder.BindUAV("gOutput"_id, output);
    const uint32_t groups = (size + kThreadGroupSize - 1) / kThreadGroupSize;
    context.Dispatch(groups, groups, slices);
  }

  uint32_t SkyLight::MakeOutputView(const GpuResource& texture, uint32_t mip)
  {
    const uint32_t view = frameViews_.emplace_back(SrvManager::GetInstance()->Allocate());
    SrvManager::GetInstance()->CreateUAVForTexture2DArray(view, texture.Get(), mip);
    return view;
  }

  uint32_t SkyLight::MakeCubeView(const GpuResource& texture, uint32_t mip, uint32_t mipLevels)
  {
    const uint32_t view = frameViews_.emplace_back(SrvManager::GetInstance()->Allocate());
    SrvManager::GetInstance()->CreateSRVForCubeMap(view, texture.Get(), kSkyFormat, mipLevels, mip);
    return view;
  }

} // namespace Tako
