#include "Mesh.h"
#include "DX12Basic.h"
#include "Mat4x4Func.h"
#include "MaterialLibrary.h"
#include "ModelBasic.h"
#include "Renderer.h"
#include "SrvManager.h"
#include "TextureManager.h"

#ifdef TAKO_EDITOR
#include "DebugUIManager.h"
#endif

#include <algorithm>
#include <limits>

namespace Tako {

  namespace {

    // 隣の三角形との境目を通るレイが、丸めでどちらにも当たらなくなるのを防ぐ（重心座標での幅）
    constexpr float kEdgeTolerance = 1.0e-5f;

    /// <summary>
    /// レイが箱に入る位置（origin + direction * t の t）。始点が箱の中なら 0、当たらなければ値なし
    /// </summary>
    std::optional<float> IntersectRayBox(const Vector3& origin, const Vector3& direction, const Vector3& boxMin, const Vector3& boxMax)
    {
      const float origins[]    = { origin.x, origin.y, origin.z };
      const float directions[] = { direction.x, direction.y, direction.z };
      const float mins[]       = { boxMin.x, boxMin.y, boxMin.z };
      const float maxs[]       = { boxMax.x, boxMax.y, boxMax.z };
      float       tNear        = 0.0f;
      float       tFar         = (std::numeric_limits<float>::max)();
      for (int axis = 0; axis < 3; ++axis) {
        // 軸に平行なレイは割れないので、その軸の範囲に居るかだけを見る
        if (directions[axis] == 0.0f) {
          if (origins[axis] < mins[axis] || origins[axis] > maxs[axis]) {
            return std::nullopt;
          }
          continue;
        }
        float t1 = (mins[axis] - origins[axis]) / directions[axis];
        float t2 = (maxs[axis] - origins[axis]) / directions[axis];
        if (t1 > t2) {
          std::swap(t1, t2);
        }
        tNear = (std::max)(tNear, t1);
        tFar  = (std::min)(tFar, t2);
        if (tNear > tFar) {
          return std::nullopt;
        }
      }
      return tNear;
    }

    /// <summary>
    /// レイが三角形に当たる位置（origin + direction * t の t）。表裏は区別しない（Möller–Trumbore）
    /// </summary>
    std::optional<float> IntersectRayTriangle(const Vector3& origin, const Vector3& direction, const Vector3& a, const Vector3& b, const Vector3& c)
    {
      const Vector3 edge1       = b - a;
      const Vector3 edge2       = c - a;
      const Vector3 p           = direction.Cross(edge2);
      const float   determinant = edge1.Dot(p);
      // レイが面と平行か、面積の無い三角形
      if (determinant == 0.0f) {
        return std::nullopt;
      }
      const float   inverse = 1.0f / determinant;
      const Vector3 s       = origin - a;
      const float   u       = s.Dot(p) * inverse;
      if (u < -kEdgeTolerance || u > 1.0f + kEdgeTolerance) {
        return std::nullopt;
      }
      const Vector3 q = s.Cross(edge1);
      const float   v = direction.Dot(q) * inverse;
      if (v < -kEdgeTolerance || u + v > 1.0f + kEdgeTolerance) {
        return std::nullopt;
      }
      const float t = edge2.Dot(q) * inverse;
      return t >= 0.0f ? std::optional<float>(t) : std::nullopt;
    }

  } // namespace

  Mesh::~Mesh()
  {
    ReleaseSRVIndex();
  }

  ///------------------------------------------------///
  ///                 PUBLIC METHODS                ///
  ///-----------------------------------------------///
  void Mesh::Initialize(ModelBasic* modelBasic, const std::vector<VertexData>& vertices, const std::vector<uint32_t>& indices, const TextureData& textureData)
  {
    modelBasic_ = modelBasic;
    dx12_ = modelBasic_->GetDX12Basic();

    vertices_ = vertices;
    indices_ = indices;
    textureData_ = textureData;

    vertexSrvIndex_ = 0;
    influenceSrvIndex_ = 0;
    uavIndex_ = 0;

    CreateVertexData();
    CreateVertexBufferView();
    CreateIndexData();
    CreateMaterialData();
    CreateTransformation();

    // ローカル AABB を計算 (Mesh エミッタの Inside/Surface/Edge スポーンで参照)
    if (!vertices_.empty()) {
      aabbLocalMin_.x = aabbLocalMax_.x = vertices_[0].position.x;
      aabbLocalMin_.y = aabbLocalMax_.y = vertices_[0].position.y;
      aabbLocalMin_.z = aabbLocalMax_.z = vertices_[0].position.z;
      for (const auto& v : vertices_) {
        if (v.position.x < aabbLocalMin_.x) aabbLocalMin_.x = v.position.x;
        if (v.position.y < aabbLocalMin_.y) aabbLocalMin_.y = v.position.y;
        if (v.position.z < aabbLocalMin_.z) aabbLocalMin_.z = v.position.z;
        if (v.position.x > aabbLocalMax_.x) aabbLocalMax_.x = v.position.x;
        if (v.position.y > aabbLocalMax_.y) aabbLocalMax_.y = v.position.y;
        if (v.position.z > aabbLocalMax_.z) aabbLocalMax_.z = v.position.z;
      }
    }
  }

  std::optional<float> Mesh::Raycast(const Vector3& origin, const Vector3& direction) const
  {
    if (vertices_.empty()) {
      return std::nullopt;
    }
    const std::optional<float> boxHit = IntersectRayBox(origin, direction, aabbLocalMin_, aabbLocalMax_);
    // ponytail: スキニング後の形は GPU にしか無いので、バインドポーズの箱で代える。正確にするならジョイントごとの箱を持つ
    if (!boxHit || hasSkinning_) {
      return boxHit;
    }

    // ponytail: 三角形を全部調べる（呼ぶのはクリックしたときだけ）。重いモデルで遅ければ BVH を作る
    const auto position = [this](uint32_t index) {
      const Vector4& p = vertices_[index].position;
      return Vector3{ p.x, p.y, p.z };
    };
    std::optional<float> nearest;
    for (size_t i = 0; i + 2 < indices_.size(); i += 3) {
      const std::optional<float> hit = IntersectRayTriangle(origin, direction, position(indices_[i]), position(indices_[i + 1]), position(indices_[i + 2]));
      if (hit && (!nearest || *hit < *nearest)) {
        nearest = hit;
      }
    }
    return nearest;
  }

  void Mesh::Submit(DrawItem item) const
  {
    if (!item.material) {
      item.material = &GetMaterial();
    }
    item.modelTextures = modelTextures_;
    item.vertexBuffer = hasSkinning_ ? &skinnedVertexBufferView_ : &vertexBufferView_;
    item.indexBuffer = &indexBufferView_;
    item.indexCount = static_cast<uint32_t>(indices_.size());
    Renderer::GetInstance()->Submit(item);
  }

  void Mesh::UpdateTransformation(const Matrix4x4& world)
  {
    // 変換行列データを更新（視点に依存しないため複数ビューで描いても同じ値になる）
    transformationData_->world = world;
    transformationData_->worldInvTranspose = Mat4x4::InverseTranspose(world);
  }

  std::unique_ptr<Mesh> Mesh::Clone() const
  {
    // メッシュのクローンを作成
    auto newMesh = std::make_unique<Mesh>();
    newMesh->Initialize(modelBasic_, vertices_, indices_, textureData_);
    newMesh->name_ = name_;
    newMesh->isVisible_ = isVisible_;
    return newMesh;
  }

  void Mesh::SetTexture(const std::string& fileName)
  {
    // 同一パスなら何もしない
    if (fileName.empty() || fileName == textureData_.texturePath) {
      return;
    }

    TextureManager::GetInstance()->LoadTexture(fileName);
    textureData_.texturePath = fileName;
    textureData_.textureIndex = TextureManager::GetInstance()->GetSRVIndex(fileName);
    material_->SetTexture("gTexture"_id, textureData_.textureIndex);
    modelTextures_[0].second = textureData_.textureIndex;
  }

  void Mesh::SetEnvironmentTexture(uint32_t envTextureIndex)
  {
    envTextureIndex_ = envTextureIndex;
    // シェーダーは enableEnvMap が無効でも宣言を持つので、未設定でも有効なテクスチャを渡す
    material_->SetTexture("gEnvironmentMap"_id, envTextureIndex != 0 ? envTextureIndex : TextureManager::GetInstance()->GetEngineDefaultSRVIndex("white.png"));
  }

  void Mesh::ReleaseSRVIndex()
  {
    // SRV インデックスの解放
    if (vertexSrvIndex_ != 0) {
      // 解放前にアロケートされているか確認
      if (SrvManager::GetInstance()->IsAllocated(vertexSrvIndex_)) {
        SrvManager::GetInstance()->Free(vertexSrvIndex_);
      }
      vertexSrvIndex_ = 0;
    }

    if (influenceSrvIndex_ != 0) {
      if (SrvManager::GetInstance()->IsAllocated(influenceSrvIndex_)) {
        SrvManager::GetInstance()->Free(influenceSrvIndex_);
      }
      influenceSrvIndex_ = 0;
    }

    if (uavIndex_ != 0) {
      if (SrvManager::GetInstance()->IsAllocated(uavIndex_)) {
        SrvManager::GetInstance()->Free(uavIndex_);
      }
      uavIndex_ = 0;
    }

    if (indexSrvIndex_ != 0) {
      if (SrvManager::GetInstance()->IsAllocated(indexSrvIndex_)) {
        SrvManager::GetInstance()->Free(indexSrvIndex_);
      }
      indexSrvIndex_ = 0;
    }

    if (skinnedVertexSrvIndex_ != 0) {
      if (SrvManager::GetInstance()->IsAllocated(skinnedVertexSrvIndex_)) {
        SrvManager::GetInstance()->Free(skinnedVertexSrvIndex_);
      }
      skinnedVertexSrvIndex_ = 0;
    }
  }

  void Mesh::InitializeSkinning(const std::map<std::string, JointWeightData>& skinClusterData, const std::map<std::string, int32_t>& jointMap)
  {
    // スキニングフラグを設定
    hasSkinning_ = true;

    // 全頂点の影響度配列を初期化（MAX_INFLUENCE 個の要素を持つ配列）
    vertexInfluences_.resize(vertices_.size());

    // すべての頂点影響度を0で初期化
    for (auto& influence : vertexInfluences_) {
      for (uint32_t i = 0; i < MAX_INFLUENCE; ++i) {
        influence.weights[i] = 0.0f;
        influence.jointIndices[i] = 0;
      }
    }

    // スキンクラスターデータから頂点影響度データを構築
    for (const auto& [jointName, jointWeightData] : skinClusterData) {
      // ジョイント名からインデックスを検索
      auto it = jointMap.find(jointName);
      if (it == jointMap.end()) {
        continue; // ジョイントが見つからない場合はスキップ
      }

      int32_t jointIndex = it->second;

      // このジョイントの影響を受ける頂点を処理
      for (const auto& vertexWeight : jointWeightData.vertexWeights) {
        uint32_t vertexIndex = vertexWeight.vertexIndex;
        float weight = vertexWeight.weight;

        // 頂点インデックスが範囲内かチェック
        if (vertexIndex >= vertexInfluences_.size()) {
          continue;
        }

        // この頂点の影響度データに追加
        auto& influence = vertexInfluences_[vertexIndex];

        // 空きスロットを探して重みとインデックスを設定
        for (uint32_t i = 0; i < MAX_INFLUENCE; ++i) {
          if (influence.weights[i] == 0.0f) {
            influence.weights[i] = weight;
            influence.jointIndices[i] = jointIndex;
            break;
          }
        }
      }
    }

    // 各頂点の重みを正規化（合計が1になるように）
    for (auto& influence : vertexInfluences_) {
      float totalWeight = 0.0f;
      for (uint32_t i = 0; i < MAX_INFLUENCE; ++i) {
        totalWeight += influence.weights[i];
      }

      // 重みの合計が0より大きい場合のみ正規化
      if (totalWeight > 0.0f) {
        float invTotalWeight = 1.0f / totalWeight;
        for (uint32_t i = 0; i < MAX_INFLUENCE; ++i) {
          influence.weights[i] *= invTotalWeight;
        }
      }
    }

    // UAV リソースを生成
    SetupSkinningUAV();
  }

  void Mesh::SkinningCompute()
  {
    if (!hasSkinning_) return;

    // 既にこのフレームでスキニングが実行されていたらスキップ
    if (skinningComputedThisFrame_) return;

    dx12_->GetContext().Transition(uavVertexOutputResource_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    CommandContext& context = dx12_->GetContext();
    CommandContext::ShaderBinder binder = context.Compute();
    binder.BindSRV("gInputVertices"_id, vertexSrvIndex_);
    binder.BindSRV("gInfluences"_id, influenceSrvIndex_);
    binder.BindUAV("gOutputVertices"_id, uavIndex_);
    binder.BindCBV("gSkinningInfo"_id, skinningInfoResource_->GetGPUVirtualAddress());

    context.Dispatch(static_cast<UINT>(vertices_.size() + 1023) / 1024, 1, 1);

    // 描画 (VBV) とパーティクル emit (SRV) の両方で読めるよう OR 状態に遷移
    dx12_->GetContext().Transition(uavVertexOutputResource_,
      D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    skinningComputedThisFrame_ = true;
  }

  ///-----------------------------------------------///
  ///                PRIVATE METHODS                ///
  ///-----------------------------------------------///

  void Mesh::CreateVertexData()
  {
    // 頂点リソースを生成
    vertexResource_ = dx12_->MakeBufferResource(sizeof(VertexData) * vertices_.size());
    // 頂点リソースをマップ
    vertexResource_->Map(0, nullptr, reinterpret_cast<void**>(&vertexData_));
    memcpy(vertexData_, vertices_.data(), sizeof(VertexData) * vertices_.size());

    vertexSrvIndex_ = SrvManager::GetInstance()->Allocate();
    SrvManager::GetInstance()->CreateSRVForStructuredBuffer(vertexSrvIndex_, vertexResource_.Get(), static_cast<UINT>(vertices_.size()), sizeof(VertexData));
  }

  void Mesh::CreateVertexBufferView()
  {
    // VertexBufferView を作成
    vertexBufferView_.BufferLocation = vertexResource_->GetGPUVirtualAddress();
    vertexBufferView_.SizeInBytes = static_cast<UINT>(sizeof(VertexData) * vertices_.size());
    vertexBufferView_.StrideInBytes = sizeof(VertexData);
  }

  void Mesh::CreateIndexData()
  {
    // インデックスリソースを生成
    indexResource_ = dx12_->MakeBufferResource(sizeof(uint32_t) * indices_.size());

    // インデックスバッファビューを作る
    indexBufferView_.BufferLocation = indexResource_->GetGPUVirtualAddress();
    indexBufferView_.SizeInBytes = static_cast<UINT>(sizeof(uint32_t) * indices_.size());
    indexBufferView_.Format = DXGI_FORMAT_R32_UINT;

    // インデックスリソースをマップ
    uint32_t* indexData = nullptr;
    indexResource_->Map(0, nullptr, reinterpret_cast<void**>(&indexData));
    memcpy(indexData, indices_.data(), sizeof(uint32_t) * indices_.size());

    indexResource_->Unmap(0, nullptr);
  }

  uint32_t Mesh::GetIndexSrvIndex()
  {
    // 初回のみ index バッファに対する StructuredBuffer SRV を遅延生成してキャッシュする。
    if (indexSrvIndex_ == 0) {
      indexSrvIndex_ = SrvManager::GetInstance()->Allocate();
      SrvManager::GetInstance()->CreateSRVForStructuredBuffer(
        indexSrvIndex_, indexResource_.Get(), static_cast<UINT>(indices_.size()), sizeof(uint32_t));
    }
    return indexSrvIndex_;
  }

  void Mesh::CreateMaterialData()
  {
    material_ = std::make_unique<Material>(&Renderer::GetInstance()->GetDefaultModelShader());
    materialData_ = &material_->Constants<MaterialConstants>();
    material_->SetTexture("gTexture"_id, textureData_.textureIndex);
    SetEnvironmentTexture(0);

    const std::array<uint32_t, kModelTextureSlots.size()> images = { textureData_.textureIndex, textureData_.normalTexture, textureData_.ormTexture, textureData_.emissiveTexture };
    for (size_t i = 0; i < images.size(); ++i) {
      const std::string_view slot = kModelTextureSlots[i];
      modelTextures_[i] = { MakeShaderParamId(slot), images[i] != 0 ? images[i] : MaterialLibrary::ResolveTexture({}, slot) };
    }

    // マテリアルデータの初期値を書き込む
    materialData_->color = textureData_.baseColor;
    materialData_->enableLighting = true;
    materialData_->enableHighlight = true;
    materialData_->uvTransform = Mat4x4::MakeIdentity();
    materialData_->shininess = 15.0f;
    materialData_->envMapCoefficient = 1.f;
    materialData_->enableEnvMap = false;
    materialData_->metallic = textureData_.metallic;
    materialData_->roughness = textureData_.roughness;
    materialData_->normalScale = textureData_.normalScale;
    materialData_->occlusionStrength = textureData_.occlusionStrength;
    materialData_->emissiveColor = { textureData_.emissiveColor.r, textureData_.emissiveColor.g, textureData_.emissiveColor.b };
    materialData_->emissiveIntensity = textureData_.emissiveIntensity;
  }

  void Mesh::CreateTransformation()
  {
    // 座標変換行列リソースを生成
    transformationResource_ = dx12_->MakeBufferResource(sizeof(Object3d::TransformationMatrix));
    // 座標変換行列リソースをマップ
    transformationResource_->Map(0, nullptr, reinterpret_cast<void**>(&transformationData_));

    // 座標変換行列データの初期値を書き込む
    transformationData_->world = Mat4x4::MakeIdentity();
    transformationData_->worldInvTranspose = Mat4x4::MakeIdentity();
  }

  void Mesh::SetupSkinningUAV()
  {
    // スキニングがない場合は何もしない
    if (!hasSkinning_) {
      return;
    }

    DX12Basic* dx12 = modelBasic_->GetDX12Basic();
    SrvManager* srvManager = SrvManager::GetInstance();

    // 1. 頂点バッファの SRV を作成
    if (vertexSrvIndex_ == 0) {
      vertexSrvIndex_ = srvManager->Allocate();
      srvManager->CreateSRVForStructuredBuffer(
        vertexSrvIndex_,
        vertexResource_.Get(),
        static_cast<UINT>(vertices_.size()),
        sizeof(VertexData)
      );
    }

    // 2. 影響度バッファのリソースを生成
    influenceResource_ = dx12->MakeBufferResource(sizeof(VertexInfluence) * vertexInfluences_.size());

    // 3. 影響度バッファに頂点影響度データをコピー
    VertexInfluence* mappedInfluences = nullptr;
    influenceResource_->Map(0, nullptr, reinterpret_cast<void**>(&mappedInfluences));
    std::memcpy(mappedInfluences, vertexInfluences_.data(), sizeof(VertexInfluence) * vertexInfluences_.size());
    influenceResource_->Unmap(0, nullptr);

    // 4. 影響度バッファの SRV を作成
    influenceSrvIndex_ = srvManager->Allocate();
    srvManager->CreateSRVForStructuredBuffer(
      influenceSrvIndex_,
      influenceResource_.Get(),
      static_cast<UINT>(vertexInfluences_.size()),
      sizeof(VertexInfluence)
    );

    // 5. 出力頂点バッファ（UAV）を生成
    dx12->CreateResourceForUAV(
      uavVertexOutputResource_,
      static_cast<UINT>(vertices_.size() * sizeof(VertexData))
    );

    // 6. UAV の作成
    uavIndex_ = srvManager->Allocate();
    srvManager->CreateUAV(
      uavIndex_,
      uavVertexOutputResource_.Get(),
      static_cast<UINT>(vertices_.size()),
      sizeof(VertexData)
    );

    // 6b. 同一リソースに対する SRV (UAV と同時 bind せず、バリアで遷移して使う)
    skinnedVertexSrvIndex_ = srvManager->Allocate();
    srvManager->CreateSRVForStructuredBuffer(
      skinnedVertexSrvIndex_,
      uavVertexOutputResource_.Get(),
      static_cast<UINT>(vertices_.size()),
      sizeof(VertexData)
    );

    // 7. スキニング情報リソースの生成
    dx12->CreateBufferResource(skinningInfoResource_, sizeof(SkinningInfo));
    skinningInfoResource_->Map(0, nullptr, reinterpret_cast<void**>(&skinningInfoData_));

    // 8. スキニング情報の初期化
    skinningInfoData_->numVertices = static_cast<uint32_t>(vertices_.size());

    // 9. スキニング用の頂点バッファビューを設定
    skinnedVertexBufferView_.BufferLocation = uavVertexOutputResource_->GetGPUVirtualAddress();
    skinnedVertexBufferView_.SizeInBytes = static_cast<UINT>(sizeof(VertexData) * vertices_.size());
    skinnedVertexBufferView_.StrideInBytes = sizeof(VertexData);
  }

} // namespace Tako