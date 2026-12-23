#include "Model.h"
#include "ModelBasic.h"
#include "DX12Basic.h"
#include "MaterialLibrary.h"
#include "TextureManager.h"
#include "SrvManager.h"
#include "LineRenderer.h"
#include "Mat4x4Func.h"
#include "QuatFunc.h"
#include "ColorFunc.h"
#include "ShadowRenderer.h"
#include "FrameTimer.h"
#include "Logger.h"
#include "StringUtility.h"

#include <assimp/GltfMaterial.h>
#include <assimp/Importer.hpp>
#include <assimp/postprocess.h>

#include <algorithm>
#include <cassert>
#include <cctype>
#include <charconv>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>

#ifdef TAKO_EDITOR
#include "EditorUI.h"
#include "DebugUIManager.h"
#include <imgui.h>
#endif

namespace Tako {

  namespace {

    constexpr float kMinDeterminant = 1.0e-20f;

    /// <summary>
    /// 拡大が 0 の軸があって、逆行列を作れない行列か
    /// </summary>
    bool IsFlattened(const Matrix4x4& matrix)
    {
      const auto& m = matrix.m;
      const float determinant = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1])
                              - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0])
                              + m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
      return std::abs(determinant) < kMinDeterminant;
    }

    /// <summary>
    /// 行列（平行移動を除く）が、長さを最大で何倍に伸ばすか。球の半径に掛けると、移した先でも球が足りる
    /// </summary>
    float MaxStretch(const Matrix4x4& matrix)
    {
      const auto&   m = matrix.m;
      const Vector3 x{ m[0][0], m[0][1], m[0][2] };
      const Vector3 y{ m[1][0], m[1][1], m[1][2] };
      const Vector3 z{ m[2][0], m[2][1], m[2][2] };
      const float   longest = (std::max)({ x.LengthSquared(), y.LengthSquared(), z.LengthSquared() });
      // 3 軸が直交していれば、一番長い軸の長さがそのまま答え。
      // 直交していないとき（軸ごとに拡大した親の下で子が回っている）は軸の長さより伸びる向きがあるので、必ず足りる値（3 軸の長さの 2 乗和の平方根）にする
      constexpr float kOrthogonalTolerance = 1.0e-4f;
      const bool      isOrthogonal         = std::abs(x.Dot(y)) + std::abs(y.Dot(z)) + std::abs(z.Dot(x)) <= kOrthogonalTolerance * longest;
      return std::sqrt(isOrthogonal ? longest : x.LengthSquared() + y.LengthSquared() + z.LengthSquared());
    }

    /// <summary>
    /// bounds を、box も入る大きさに広げる（bounds が値なしなら box にする）
    /// </summary>
    void Extend(std::optional<AABB>& bounds, const AABB& box)
    {
      if (!bounds) {
        bounds = box;
        return;
      }
      bounds->min = { (std::min)(bounds->min.x, box.min.x), (std::min)(bounds->min.y, box.min.y), (std::min)(bounds->min.z, box.min.z) };
      bounds->max = { (std::max)(bounds->max.x, box.max.x), (std::max)(bounds->max.y, box.max.y), (std::max)(bounds->max.z, box.max.z) };
    }

    /// <summary>
    /// ローカルの箱を囲む球を、world でワールドへ移して描画物の範囲にする
    /// </summary>
    void SetBounds(DrawItem& item, const AABB& local, const Matrix4x4& world)
    {
      item.boundsCenter = Mat4x4::Transform(world, (local.min + local.max) * 0.5f);
      item.boundsRadius = (local.max - local.min).Length() * 0.5f * MaxStretch(world);
    }

    /// <summary>
    /// URI の %XX を元の文字に戻す
    /// </summary>
    std::string DecodeUri(const std::string& uri)
    {
      std::string decoded;
      decoded.reserve(uri.size());
      for (size_t i = 0; i < uri.size(); ++i) {
        if (uri[i] == '%' && i + 2 < uri.size()) {
          unsigned int byte = 0;
          const char*  last = uri.data() + i + 3;
          if (std::from_chars(uri.data() + i + 1, last, byte, 16).ptr == last) {
            decoded.push_back(static_cast<char>(byte));
            i += 2;
            continue;
          }
        }
        decoded.push_back(uri[i]);
      }
      return decoded;
    }

    /// <summary>
    /// モデルのファイルに書かれた画像のパスを TextureManager のキーにする。モデルの隣を先に探し、無ければ resources/Texture/ からの名前として返す
    /// </summary>
    std::string ResolveTextureKey(const std::filesystem::path& modelDirectory, const std::string& written)
    {
      namespace fs = std::filesystem;

      // 絶対パスは書き出した PC の場所なので、ファイル名だけを使う
      const auto toRelative = [](const std::string& name) {
        const fs::path path = StringUtility::ConvertString(name);
        return path.is_absolute() ? path.filename() : path;
      };

      // glTF の画像のパスは URI で、空白や日本語が %XX になっている（Assimp は元に戻さない）
      for (const std::string& name : { written, DecodeUri(written) }) {
        const fs::path  beside = (modelDirectory / toRelative(name)).lexically_normal();
        std::error_code ec;
        if (!fs::is_regular_file(beside, ec)) {
          continue;
        }
        // resources/Texture/ の中を指していれば、そこからの名前に揃える（同じ画像のキーを 1 つにする）
        const std::string  key        = StringUtility::ConvertString(beside.generic_wstring());
        const std::string& textureDir = TextureManager::GetInstance()->GetDirectoryPath();
        return key.starts_with(textureDir) ? key.substr(textureDir.size()) : key;
      }
      return StringUtility::ConvertString(toRelative(written).generic_wstring());
    }

    /// <summary>
    /// モデルのファイルに書かれた、type の画像のパス（無ければ空）
    /// </summary>
    std::string GetTexturePath(const aiMaterial& material, aiTextureType type)
    {
      aiString path;
      return material.GetTexture(type, 0, &path) == AI_SUCCESS ? path.C_Str() : std::string();
    }

    /// <summary>
    /// PBR シェーダーが使う値と画像を読む。ファイルに無い物は、data の値のままにする
    /// </summary>
    /// <param name="linearColors">色がリニアで書かれたファイルか（glTF）</param>
    void ReadPbrMaterial(const aiMaterial& material, const std::filesystem::path& modelDirectory, bool linearColors, TextureData& data)
    {
      material.Get(AI_MATKEY_METALLIC_FACTOR, data.metallic);
      material.Get(AI_MATKEY_ROUGHNESS_FACTOR, data.roughness);
      material.Get(AI_MATKEY_GLTF_TEXTURE_SCALE(aiTextureType_NORMALS, 0), data.normalScale);
      material.Get(AI_MATKEY_GLTF_TEXTURE_STRENGTH(aiTextureType_LIGHTMAP, 0), data.occlusionStrength);
      material.Get(AI_MATKEY_EMISSIVE_INTENSITY, data.emissiveIntensity);
      if (aiColor3D emissive; material.Get(AI_MATKEY_COLOR_EMISSIVE, emissive) == AI_SUCCESS) {
        const Color color(emissive.r, emissive.g, emissive.b);
        data.emissiveColor = linearColors ? color.ToSRGB() : color;
      }

      const auto resolve = [&modelDirectory](const std::string& path, std::string_view slot) {
        return path.empty() ? 0u : MaterialLibrary::ResolveTexture(ResolveTextureKey(modelDirectory, path), slot);
      };
      data.normalTexture   = resolve(GetTexturePath(material, aiTextureType_NORMALS), "gNormalTexture");
      data.emissiveTexture = resolve(GetTexturePath(material, aiTextureType_EMISSIVE), "gEmissiveTexture");

      // glTF は粗さ（g）と金属（b）を 1 枚に入れる。粗さと金属が別の画像の形式（.obj の map_Pr・map_Pm）は使わない
      const std::string roughnessMetallic = GetTexturePath(material, aiTextureType_DIFFUSE_ROUGHNESS);
      if (!roughnessMetallic.empty() && roughnessMetallic == GetTexturePath(material, aiTextureType_METALNESS)) {
        data.ormTexture = resolve(roughnessMetallic, "gOrmTexture");
        // ponytail: AO が別の画像のモデルでは、AO を使わない（r に何が入っているか決まっていない）。要るなら、読むときに 1 枚へまとめる
        if (GetTexturePath(material, aiTextureType_LIGHTMAP) != roughnessMetallic) {
          data.occlusionStrength = 0.0f;
        }
      }
    }

    /// <summary>
    /// エディタでは Console に警告として出し、エディタの無い構成では VS の出力へ出す
    /// </summary>
    void Warn(const std::string& message)
    {
#ifdef TAKO_EDITOR
      DebugUIManager::GetInstance()->AddLog(message, DebugUIManager::LogType::Warning);
#else
      Logger::Log(message + "\n");
#endif
    }

    using NamedAnimations = std::vector<std::pair<std::string, Animation>>;

    /// <summary>
    /// ファイルに入っているアニメーションを、中の名前（無ければ Animation_番号）と組にして全部読む。読めなければ空
    /// </summary>
    NamedAnimations ReadAnimations(const std::string& filePath)
    {
      NamedAnimations  result;
      Assimp::Importer importer;
      const aiScene*   scene = importer.ReadFile(filePath.c_str(), 0);
      if (!scene) {
        Warn("Animation file could not be read: " + filePath + " (" + importer.GetErrorString() + ")");
        return result;
      }

      for (uint32_t animIndex = 0; animIndex < scene->mNumAnimations; ++animIndex) {
        const aiAnimation* source = scene->mAnimations[animIndex];
        Animation          animation;
        animation.duration = static_cast<float>(source->mDuration / source->mTicksPerSecond);

        std::string animName = source->mName.C_Str();
        if (animName.empty()) {
          animName = "Animation_" + std::to_string(animIndex);
        }

        for (uint32_t channelIndex = 0; channelIndex < source->mNumChannels; ++channelIndex) {
          const aiNodeAnim* channel       = source->mChannels[channelIndex];
          NodeAnimation&    nodeAnimation = animation.nodeAnimations[channel->mNodeName.C_Str()];

          for (uint32_t keyIndex = 0; keyIndex < channel->mNumPositionKeys; ++keyIndex) {
            const aiVectorKey& key = channel->mPositionKeys[keyIndex];
            // 右手系から左手系へ（ReadNode と同じ変換）
            nodeAnimation.translate.keyFrames.push_back({ static_cast<float>(key.mTime / source->mTicksPerSecond), Vector3(-key.mValue.x, key.mValue.y, key.mValue.z) });
          }
          for (uint32_t keyIndex = 0; keyIndex < channel->mNumRotationKeys; ++keyIndex) {
            const aiQuatKey& key = channel->mRotationKeys[keyIndex];
            nodeAnimation.rotate.keyFrames.push_back({ static_cast<float>(key.mTime / source->mTicksPerSecond), Quaternion(key.mValue.x, -key.mValue.y, -key.mValue.z, key.mValue.w) });
          }
          for (uint32_t keyIndex = 0; keyIndex < channel->mNumScalingKeys; ++keyIndex) {
            const aiVectorKey& key = channel->mScalingKeys[keyIndex];
            nodeAnimation.scale.keyFrames.push_back({ static_cast<float>(key.mTime / source->mTicksPerSecond), Vector3(key.mValue.x, key.mValue.y, key.mValue.z) });
          }
        }
        result.emplace_back(std::move(animName), std::move(animation));
      }
      return result;
    }

    /// <summary>
    /// パスのファイル名から拡張子を除いた部分（"Player/Run.gltf" なら "Run"）
    /// </summary>
    std::string FileStem(const std::string& file)
    {
      const size_t slash = file.find_last_of('/');
      const size_t begin = slash == std::string::npos ? 0 : slash + 1;
      const size_t dot   = file.find_last_of('.');
      return file.substr(begin, dot != std::string::npos && dot > begin ? dot - begin : std::string::npos);
    }

  } // namespace

  // 静的メンバー変数の定義
  bool Model::s_showSkeletonDebug = false;

  Model::~Model()
  {
    ReleaseSkinningSRVIndex();
  }

  ///------------------------------------------------///
  ///                 PUBLIC METHODS                ///
  ///-----------------------------------------------///

  void Model::Initialize(ModelBasic* modelBasic, const std::string& fileName)
  {
    modelBasic_ = modelBasic;
    dx12_ = modelBasic_->GetDX12Basic();
    directoryFolderName_ = modelBasic_->GetDirectoryFolderName();
    ModelFolderName_ = modelBasic_->GetModelFolderName();
    modelFileName_ = fileName;
    hasAnimation_ = false;  // LoadModelFile で自動設定される
    hasSkeleton_ = false;   // LoadModelFile で自動設定される
    paletteSrvIndex_ = 0;
    expandState_ = 0;
    hoveredJointIndex_ = -1;
    animationSpeed_ = 1.0f;
    isPaused_ = false;

    // obj ファイルの読み込み（この中で hasAnimation_と hasSkeleton_が自動設定される）
    LoadModelFile(directoryFolderName_ + "/" + ModelFolderName_, fileName);

    // アニメーションの読み込み
    if (hasAnimation_) {
      LoadAnimationFile(directoryFolderName_ + "/" + ModelFolderName_, fileName);
    }

    // skeleton の生成とメッシュのスキンニングデータの初期化
    if (hasSkeleton_) {
      skeleton_ = CreateSkeleton(rootNode_);
      InitializeMatrixPalette();

      for (size_t i = 0; i < meshes_.size(); ++i) {
        if (i < meshSkinClusterData_.size() && !meshSkinClusterData_[i].skinClusterData.empty()) {
          // 各メッシュに専用のスキンクラスターデータを設定
          meshes_[i]->InitializeSkinning(meshSkinClusterData_[i].skinClusterData, skeleton_.jointMap);
        }
      }
      InitializeJointBounds();
    }
  }

  void Model::InitializeFromPrimitive(ModelBasic* modelBasic, std::unique_ptr<Mesh> mesh, const std::string& debugName)
  {
    modelBasic_ = modelBasic;
    dx12_ = modelBasic_->GetDX12Basic();
    modelFileName_ = debugName;
    rootNode_.localMatrix = Mat4x4::MakeIdentity();
    hasAnimation_ = false;
    hasSkeleton_ = false;
    paletteSrvIndex_ = 0;
    expandState_ = 0;
    hoveredJointIndex_ = -1;
    animationSpeed_ = 1.0f;
    isPaused_ = false;
    meshes_.push_back(std::move(mesh));
  }

  void Model::Finalize()
  {
    // スキニング関連リソースの解放
    ReleaseSkinningSRVIndex();

    // メッシュの解放（unique_ptr が自動で delete する）
    meshes_.clear();
  }

  void Model::Update()
  {
    // アニメーションがある場合
    if (hasAnimation_) {
      // 一時停止中でない場合のみアニメーション時間を更新
      if (!isPaused_) {
        // アニメーション時間の更新（再生速度とタイムスケールを適用）
        UpdateAnimation(animationSpeed_ * FrameTimer::GetInstance()->GetDeltaTime());
      }

      // ノード階層のアニメーション更新（スキニングの有無に関わらず実行）
      // 一時停止中でも現在のポーズは表示する必要があるため、この処理は実行する
      if (!currentAnimationName_.empty() && animationTimes_.find(currentAnimationName_) != animationTimes_.end()) {
        UpdateNodeHierarchyAnimation(rootNode_, animationTimes_[currentAnimationName_]);
      }
    }

    // スケルトンアニメーションの場合
    if (hasSkeleton_ && hasAnimation_) {
      // すべてのメッシュのスキニング状態をリセット
      for (auto& mesh : meshes_) {
        mesh->ResetSkinningState();
      }
      // スキニング処理の準備（ボーン行列の更新など）
      PrepareSkinning();
    }
  }

  void Model::Draw(const DrawItem& item, const Matrix4x4& world, std::span<const MeshDrawSlot> slots)
  {
    // スキニング処理の実行（ComputeShader による頂点変形）
    ExecuteSkinning();

    if (hasSkeleton_ || meshes_.size() <= 1) {
      // スキニングモデルと単一メッシュは描画物の変換行列でそのまま描く
      const std::optional<AABB> poseBounds = GetPoseBounds();
      for (size_t i = 0; i < meshes_.size(); ++i) {
        DrawItem    meshItem = item;
        const Mesh& mesh     = *meshes_[i];
        // スキニングで動く頂点はポーズの箱で、動かない頂点はメッシュの箱で囲む
        SetBounds(meshItem, poseBounds && mesh.HasSkinning() ? *poseBounds : AABB{ mesh.GetAABBLocalMin(), mesh.GetAABBLocalMax() }, world);
        SubmitMesh(i, meshItem, slots);
      }
    }
    else {
      // マルチメッシュモデル（スキニングなし）の場合はノード階層で描画
      // アニメーションがある場合は、更新された rootNode の localMatrix を使用
      Matrix4x4 rootTransform = hasAnimation_ ? rootNode_.localMatrix : Mat4x4::MakeIdentity();
      ProcessNodeHierarchy(rootNode_, rootTransform, world, item, slots);
    }

    // skeleton の描画
#ifdef TAKO_EDITOR
    if (hasSkeleton_ && s_showSkeletonDebug) {
      DrawSkeleton(world);
    }
#endif
  }

  void Model::DrawInstanced(const DrawItem& item)
  {
    // インスタンシング描画ではスキニングは未対応
    if (hasSkeleton_) {
#ifdef TAKO_EDITOR
      DebugUIManager::GetInstance()->AddLog(
        "Warning: Instanced drawing is not supported for skinned models",
        DebugUIManager::LogType::Warning);
#endif

      return;
    }

    for (auto& mesh : meshes_) {
      if (!mesh->IsVisible()) continue;
      mesh->Submit(item);
    }
  }

  void Model::SetMaterial(size_t meshIndex, std::shared_ptr<Material> material)
  {
    if (meshIndex < meshes_.size()) {
      meshes_[meshIndex]->SetMaterial(std::move(material));
    }
  }

  void Model::LoadModelFile(const std::string& directoryPath, const std::string& fileName)
  {
    Assimp::Importer importer;
    std::string filePath = directoryPath + "/" + fileName;
    const std::filesystem::path modelDirectory = std::filesystem::path(StringUtility::ConvertString(filePath)).parent_path();

    const aiScene* scene = importer.ReadFile(filePath.c_str(),
      aiProcess_FlipWindingOrder |
      aiProcess_FlipUVs |
      aiProcess_CalcTangentSpace |
      aiProcess_GenSmoothNormals |
      aiProcess_GenUVCoords |
      aiProcess_JoinIdenticalVertices |
      aiProcess_Triangulate
    );
    assert(scene->HasMeshes());

    // glTF の色はリニアで書く決まりなので、エンジンの色（sRGB）に直して持つ
    std::string extension = std::filesystem::path(fileName).extension().string();
    std::ranges::transform(extension, extension.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const bool linearColors = extension == ".gltf" || extension == ".glb";

    // アニメーションの有無を自動判定
    hasAnimation_ = scene->HasAnimations();

    // スケルトン（ボーン）の有無を自動判定
    hasSkeleton_ = false;
    for (uint32_t i = 0; i < scene->mNumMeshes; ++i) {
      if (scene->mMeshes[i]->mNumBones > 0) {
        hasSkeleton_ = true;
        break;
      }
    }

    // ルートノードの読み込み
    rootNode_ = ReadNode(scene->mRootNode);

    // メッシュごとのスキンクラスターデータを準備
    meshSkinClusterData_.resize(scene->mNumMeshes);

    // メッシュ名の重複を一意化するためのカウンタ（同名メッシュを "_2","_3" で区別）
    std::unordered_map<std::string, int> meshNameCountMap;

    // メッシュの解析
    for (uint32_t meshIndex = 0; meshIndex < scene->mNumMeshes; meshIndex++) {
      aiMesh* mesh = scene->mMeshes[meshIndex];

      bool hasTexCoords = mesh->HasTextureCoords(0);
      bool hasNormal = mesh->HasNormals();

      // 頂点の解析
      std::vector<VertexData> vertices(mesh->mNumVertices);
      for (uint32_t vertexIndex = 0; vertexIndex < mesh->mNumVertices; ++vertexIndex) {
        aiVector3D& position = mesh->mVertices[vertexIndex];
        vertices[vertexIndex].position = { -position.x, position.y, position.z, 1.0f };

        if (hasTexCoords) {
          aiVector3D& texcoord = mesh->mTextureCoords[0][vertexIndex];
          vertices[vertexIndex].texcoord = { texcoord.x, texcoord.y };
        }
        else {
          vertices[vertexIndex].texcoord = { 0.0f, 0.0f };
        }

        if (hasNormal) {
          aiVector3D& normal = mesh->mNormals[vertexIndex];
          vertices[vertexIndex].normal = { -normal.x, normal.y, normal.z };
        }
        else {
          vertices[vertexIndex].normal = { 0.0f, 1.0f, 0.0f };
        }
      }

      // インデックスの解析
      std::vector<uint32_t> indices;
      for (uint32_t faceIndex = 0; faceIndex < mesh->mNumFaces; ++faceIndex) {
        aiFace& face = mesh->mFaces[faceIndex];
        assert(face.mNumIndices == 3);

        for (uint32_t element = 0; element < face.mNumIndices; ++element) {
          indices.push_back(face.mIndices[element]);
        }
      }

      // このメッシュのボーン情報を収集
      for (uint32_t boneIndex = 0; boneIndex < mesh->mNumBones; ++boneIndex) {
        aiBone* bone = mesh->mBones[boneIndex];
        std::string jointName = bone->mName.C_Str();

        // このメッシュ専用のスキンクラスターデータをチェック
        auto& meshSkinData = meshSkinClusterData_[meshIndex].skinClusterData;

        // まだこのジョイントが存在しない場合は逆バインド行列を設定
        if (meshSkinData.find(jointName) == meshSkinData.end()) {
          JointWeightData& jointWeightData = meshSkinData[jointName];

          aiMatrix4x4 bindPoseMatrixAssimp = bone->mOffsetMatrix.Inverse();
          aiVector3D scale, translate;
          aiQuaternion rotate;
          bindPoseMatrixAssimp.Decompose(scale, rotate, translate);

          Matrix4x4 bindPoseMatrix = Mat4x4::MakeAffine(
            { scale.x, scale.y, scale.z },
            { rotate.x, -rotate.y, -rotate.z, rotate.w },
            { -translate.x, translate.y, translate.z });
          jointWeightData.inverseBindMatrix = Mat4x4::Inverse(bindPoseMatrix);
        }

        // 頂点ウェイトデータを追加
        JointWeightData& jointWeightData = meshSkinData[jointName];
        for (uint32_t weightIndex = 0; weightIndex < bone->mNumWeights; ++weightIndex) {
          jointWeightData.vertexWeights.push_back({
            .weight = bone->mWeights[weightIndex].mWeight,
            .vertexIndex = bone->mWeights[weightIndex].mVertexId
            });
        }
      }

      // グローバルなスキンクラスターデータも更新（スケルトン生成用）
      for (const auto& [jointName, jointData] : meshSkinClusterData_[meshIndex].skinClusterData) {
        if (skinClusterData_.find(jointName) == skinClusterData_.end()) {
          skinClusterData_[jointName] = jointData;
        }
      }

      // マテリアルの読み込み
      TextureData textureData;
      // デフォルトのベースカラーを白に設定
      textureData.baseColor = Color::kWhite;

      if (mesh->mMaterialIndex < scene->mNumMaterials) {
        aiMaterial* material = scene->mMaterials[mesh->mMaterialIndex];

        // ベースカラーの読み込み（PBR マテリアルの場合は BASE_COLOR も試す）
        aiColor4D baseColor;
        if (material->Get(AI_MATKEY_COLOR_DIFFUSE, baseColor) == AI_SUCCESS || material->Get(AI_MATKEY_BASE_COLOR, baseColor) == AI_SUCCESS) {
          const Color color(baseColor.r, baseColor.g, baseColor.b, baseColor.a);
          textureData.baseColor = linearColors ? color.ToSRGB() : color;
        }

        // テクスチャの読み込み
        if (material->GetTextureCount(aiTextureType_DIFFUSE) > 0) {
          aiString texturePath;
          material->GetTexture(aiTextureType_DIFFUSE, 0, &texturePath);
          textureData.texturePath = ResolveTextureKey(modelDirectory, texturePath.C_Str());
          TextureManager::GetInstance()->LoadTexture(textureData.texturePath);
          textureData.textureIndex = TextureManager::GetInstance()->GetSRVIndex(textureData.texturePath);
        }
        else {
          textureData.texturePath = "";
          textureData.textureIndex = TextureManager::GetInstance()->GetEngineDefaultSRVIndex("white.dds");
        }

        ReadPbrMaterial(*material, modelDirectory, linearColors, textureData);
      }

      // メッシュデータの保存
      auto newMesh = std::make_unique<Mesh>();
      newMesh->Initialize(modelBasic_, vertices, indices, textureData);

      // メッシュ名を設定（空名はインデックスで補完、同名は "_2","_3" で一意化）
      std::string meshName = mesh->mName.C_Str();
      if (meshName.empty()) {
        meshName = "mesh_" + std::to_string(meshIndex);
      }
      const int duplicateCount = ++meshNameCountMap[meshName];
      if (duplicateCount > 1) {
        meshName += "_" + std::to_string(duplicateCount);
      }
      newMesh->SetName(meshName);

      meshes_.push_back(std::move(newMesh));
    }
  }

  std::unique_ptr<Model> Model::Clone() const
  {
    auto newModel = std::make_unique<Model>();
    newModel->modelBasic_ = this->modelBasic_;
    newModel->dx12_ = this->dx12_;
    newModel->directoryFolderName_ = this->directoryFolderName_;
    newModel->ModelFolderName_ = this->ModelFolderName_;
    newModel->modelFileName_ = this->modelFileName_;
    newModel->hasAnimation_ = this->hasAnimation_;
    newModel->hasSkeleton_ = this->hasSkeleton_;
    newModel->rootNode_ = this->rootNode_;
    newModel->meshSkinClusterData_ = this->meshSkinClusterData_;
    newModel->expandState_ = this->expandState_;
    newModel->hoveredJointIndex_ = this->hoveredJointIndex_;
    newModel->animationSpeed_ = this->animationSpeed_;
    newModel->isPaused_ = this->isPaused_;

    if (this->hasSkeleton_) {
      newModel->skeleton_ = this->skeleton_;
      newModel->skinClusterData_ = this->skinClusterData_;
      newModel->jointBounds_ = this->jointBounds_;
      newModel->InitializeMatrixPalette();
    }

    if (this->hasAnimation_) {
      newModel->animations_ = this->animations_;
      newModel->externalAnimationNames_ = this->externalAnimationNames_;
      newModel->currentAnimationName_ = this->currentAnimationName_;
      // 各アニメーションの時間をリセット
      for (const auto& [name, animation] : this->animations_) {
        newModel->animationTimes_[name] = 0.0f;
      }
    }

    // Mesh のクローンを作成
    for (size_t i = 0; i < meshes_.size(); ++i) {
      auto newMesh = meshes_[i]->Clone();
      if (this->hasSkeleton_ && i < this->meshSkinClusterData_.size() && !this->meshSkinClusterData_[i].skinClusterData.empty()) {
        // 各メッシュに専用のスキンクラスターデータを設定
        newMesh->InitializeSkinning(this->meshSkinClusterData_[i].skinClusterData, this->skeleton_.jointMap);
      }
      newModel->meshes_.push_back(std::move(newMesh));
    }

    return newModel;
  }

  void Model::SetShininess(float shininess)
  {
    for (auto& mesh : meshes_) {
      mesh->SetShininess(shininess);
    }
  }

  void Model::SetEnableLighting(bool enableLighting)
  {
    for (auto& mesh : meshes_) {
      mesh->SetEnableLighting(enableLighting);
    }
  }

  void Model::SetEnableHighlight(bool enableHighlight)
  {
    for (auto& mesh : meshes_) {
      mesh->SetEnableHighlight(enableHighlight);
    }
  }

  void Model::SetMaterialColor(const Color& color)
  {
    for (auto& mesh : meshes_) {
      mesh->SetMaterialColor(color);
    }
  }

  Color Model::GetMaterialColor() const
  {
    if (!meshes_.empty()) {
      return meshes_[0]->GetMaterialColor();
    }
    return Color::kWhite;
  }

  void Model::SetUvTransform(const Transform& uvTransform)
  {
    for (auto& mesh : meshes_) {
      mesh->SetUvTransform(uvTransform);
    }
  }

  void Model::SetEnvironmentTexture(uint32_t textureIndex)
  {
    for (auto& mesh : meshes_) {
      mesh->SetEnvironmentTexture(textureIndex);
    }
  }

  void Model::SetEnableEnvMap(bool enableEnvMap)
  {
    for (auto& mesh : meshes_) {
      mesh->SetEnableEnvMap(enableEnvMap);
    }
  }

  void Model::SetEnvMapCoefficient(float coefficient)
  {
    for (auto& mesh : meshes_) {
      mesh->SetEnvMapCoefficient(coefficient);
    }
  }

  void Model::SetTexture(const std::string& fileName)
  {
    for (auto& mesh : meshes_) {
      mesh->SetTexture(fileName);
    }
  }

  Mesh* Model::GetMeshByName(const std::string& name) const
  {
    for (const auto& mesh : meshes_) {
      if (mesh->GetName() == name) {
        return mesh.get();
      }
    }
    return nullptr;
  }

  std::vector<std::string> Model::GetMeshNames() const
  {
    std::vector<std::string> names;
    names.reserve(meshes_.size());
    for (const auto& mesh : meshes_) {
      names.push_back(mesh->GetName());
    }
    return names;
  }

  void Model::SetMeshVisible(const std::string& name, bool visible)
  {
    if (Mesh* mesh = GetMeshByName(name)) {
      mesh->SetVisible(visible);
    }
#ifdef TAKO_EDITOR
    else {
      DebugUIManager::GetInstance()->AddLog(
        "Warning: Mesh '" + name + "' not found in model '" + modelFileName_ + "'",
        DebugUIManager::LogType::Warning);
    }
#endif
  }

  bool Model::IsMeshVisible(const std::string& name) const
  {
    const Mesh* mesh = GetMeshByName(name);
    return mesh != nullptr && mesh->IsVisible();
  }

  Matrix4x4 Model::GetJointWorldMatrix(const std::string& jointName, const Matrix4x4& worldMatrix) const
  {
    // スケルトンがない場合は単位行列を返す
    if (!hasSkeleton_) {
      return Mat4x4::MakeIdentity();
    }

    // Joint 名からインデックスを検索
    auto it = skeleton_.jointMap.find(jointName);
    if (it == skeleton_.jointMap.end()) {
      // Joint が見つからない場合は単位行列を返す
#ifdef TAKO_EDITOR
      DebugUIManager::GetInstance()->AddLog(
        "Warning: Joint '" + jointName + "' not found in skeleton",
        DebugUIManager::LogType::Warning);
#endif

      return Mat4x4::MakeIdentity();
    }

    int32_t jointIndex = it->second;
    if (jointIndex < 0 || jointIndex >= static_cast<int32_t>(skeleton_.joints.size())) {
      return Mat4x4::MakeIdentity();
    }

    // Joint の skeletonSpaceMatrix とワールド行列を掛け合わせて返す
    const Joint& joint = skeleton_.joints[jointIndex];
    return joint.skeletonSpaceMatrix * worldMatrix;
  }

  void Model::ProcessNodeHierarchy(const Node& node, const Matrix4x4& parentGlobalMatrix, const Matrix4x4& world, const DrawItem& item, std::span<const MeshDrawSlot> slots)
  {
    // このノードのグローバル行列を計算（親の変換を適用）
    Matrix4x4 globalMatrix = Mat4x4::Multiply(node.localMatrix, parentGlobalMatrix);

    // このノードに関連付けられたメッシュを処理
    for (int meshIndex : node.meshIndices) {
      if (meshIndex < static_cast<int>(meshes_.size())) {
        // メッシュのワールド変換行列を計算
        Matrix4x4 meshWorldMatrix = Mat4x4::Multiply(globalMatrix, world);

        // メッシュのトランスフォーム情報を更新し、その変換行列で描く
        meshes_[meshIndex]->UpdateTransformation(meshWorldMatrix);
        DrawItem meshItem = item;
        meshItem.transform = meshes_[meshIndex]->GetTransformAddress();
        SetBounds(meshItem, AABB{ meshes_[meshIndex]->GetAABBLocalMin(), meshes_[meshIndex]->GetAABBLocalMax() }, meshWorldMatrix);
        SubmitMesh(meshIndex, meshItem, slots);
      }
    }

    // 子ノードを再帰的に処理
    for (const Node& child : node.children) {
      ProcessNodeHierarchy(child, globalMatrix, world, item, slots);
    }
  }

  template<class Fn>
  void Model::ForEachVisibleMesh(const Matrix4x4& world, std::span<const MeshDrawSlot> slots, Fn&& fn) const
  {
    // 表示の決まりは SubmitMesh と同じ
    const auto call = [&](size_t meshIndex, const Matrix4x4& meshWorld) {
      if (meshIndex < slots.size() ? slots[meshIndex].visible : meshes_[meshIndex]->IsVisible()) {
        fn(*meshes_[meshIndex], meshWorld);
      }
    };

    // メッシュごとの行列は Draw と同じ
    if (hasSkeleton_ || meshes_.size() <= 1) {
      for (size_t i = 0; i < meshes_.size(); ++i) {
        call(i, world);
      }
      return;
    }
    const auto visit = [&](const auto& self, const Node& node, const Matrix4x4& parentGlobalMatrix) -> void {
      const Matrix4x4 globalMatrix = Mat4x4::Multiply(node.localMatrix, parentGlobalMatrix);
      for (int meshIndex : node.meshIndices) {
        if (meshIndex < static_cast<int>(meshes_.size())) {
          call(static_cast<size_t>(meshIndex), Mat4x4::Multiply(globalMatrix, world));
        }
      }
      for (const Node& child : node.children) {
        self(self, child, globalMatrix);
      }
    };
    visit(visit, rootNode_, hasAnimation_ ? rootNode_.localMatrix : Mat4x4::MakeIdentity());
  }

  std::optional<float> Model::Raycast(const Vector3& origin, const Vector3& direction, const Matrix4x4& world, std::span<const MeshDrawSlot> slots) const
  {
    std::optional<float> nearest;
    ForEachVisibleMesh(world, slots, [&](const Mesh& mesh, const Matrix4x4& meshWorld) {
      // つぶれたメッシュは見えず、逆行列も作れない
      if (IsFlattened(meshWorld)) {
        return;
      }
      // 向きを正規化しないので、ローカルで求めた t がそのままワールドでの t になる
      const Matrix4x4            toLocal = Mat4x4::Inverse(meshWorld);
      const std::optional<float> hit     = mesh.Raycast(Mat4x4::Transform(toLocal, origin), Mat4x4::TransformNormal(toLocal, direction));
      if (hit && (!nearest || *hit < *nearest)) {
        nearest = hit;
      }
    });
    return nearest;
  }

  void Model::AppendTriangles(const Matrix4x4& world, std::vector<Vector3>& positions, std::vector<uint32_t>& indices) const
  {
    ForEachVisibleMesh(world, {}, [&](const Mesh& mesh, const Matrix4x4& meshWorld) {
      const uint32_t base = static_cast<uint32_t>(positions.size());
      for (const VertexData& vertex : mesh.GetVertices()) {
        positions.push_back(Mat4x4::Transform(meshWorld, { vertex.position.x, vertex.position.y, vertex.position.z }));
      }
      for (const uint32_t index : mesh.GetIndices()) {
        indices.push_back(base + index);
      }
    });
  }

  std::optional<AABB> Model::GetWorldBounds(const Matrix4x4& world, std::span<const MeshDrawSlot> slots) const
  {
    std::optional<AABB> bounds;
    ForEachVisibleMesh(world, slots, [&](const Mesh& mesh, const Matrix4x4& meshWorld) {
      const Vector3& localMin = mesh.GetAABBLocalMin();
      const Vector3& localMax = mesh.GetAABBLocalMax();
      // 回した箱を囲むので、8 つの角を全部移す
      // ponytail: スキニング付きはバインドポーズの箱（Mesh::Raycast と同じ割り切り）
      for (int corner = 0; corner < 8; ++corner) {
        const Vector3 p = Mat4x4::Transform(meshWorld, { (corner & 1) ? localMax.x : localMin.x, (corner & 2) ? localMax.y : localMin.y, (corner & 4) ? localMax.z : localMin.z });
        if (!bounds) {
          bounds = AABB{ p, p };
        }
        bounds->min = { (std::min)(bounds->min.x, p.x), (std::min)(bounds->min.y, p.y), (std::min)(bounds->min.z, p.z) };
        bounds->max = { (std::max)(bounds->max.x, p.x), (std::max)(bounds->max.y, p.y), (std::max)(bounds->max.z, p.z) };
      }
    });
    return bounds;
  }

  void Model::SubmitMesh(size_t meshIndex, DrawItem item, std::span<const MeshDrawSlot> slots) const
  {
    if (meshIndex >= slots.size()) {
      if (meshes_[meshIndex]->IsVisible()) {
        meshes_[meshIndex]->Submit(item);
      }
      return;
    }
    const MeshDrawSlot& slot = slots[meshIndex];
    if (!slot.visible) {
      return;
    }
    item.material   = slot.material ? slot.material : item.material;
    item.properties = slot.properties;
    meshes_[meshIndex]->Submit(item);
  }

  ///-----------------------------------------------///
  ///                PRIVATE METHODS                ///
  ///-----------------------------------------------///

  void Model::DrawSkeleton(Matrix4x4 world)
  {
    // Draw each joint as a sphere and draw lines between joints to represent bones
    for (const Joint& joint : skeleton_.joints) {
      // Calculate the position of the joint in world space
      Matrix4x4 jointWorldMatrix = joint.skeletonSpaceMatrix * world;
      Vector3 jointPosition = Mat4x4::Transform(jointWorldMatrix, Vector3(0.0f, 0.0f, 0.0f));

      // Draw line to parent joint if it exists
      if (joint.parentIndex) {
        const Joint& parentJoint = skeleton_.joints[*joint.parentIndex];

        // Calculate the position of the parent joint in world space
        Matrix4x4 parentWorldMatrix = parentJoint.skeletonSpaceMatrix * world;
        Vector3 parentPosition = Mat4x4::Transform(parentWorldMatrix, Vector3(0.0f, 0.0f, 0.0f));

        // ホバー中のジョイントに関連する線は赤色で表示
        Vector4 lineColor = Color::kWhite;
        if (hoveredJointIndex_ == joint.index || hoveredJointIndex_ == *joint.parentIndex) {
          lineColor = Vector4(1.0f, 0.0f, 0.0f, 1.0f);  // 赤色
        }

        AABB aabb{
          jointPosition - Vector3(0.01f, 0.01f, 0.01f),
          jointPosition + Vector3(0.01f, 0.01f, 0.01f)
        };
        LineRenderer::GetInstance()->DrawAABB(aabb, lineColor);

        // Draw a line between the current joint and its parent
        LineRenderer::GetInstance()->DrawLine(
          jointPosition,
          parentPosition,
          lineColor
        );
      }
    }
  }

  void Model::DrawImGui()
  {
#ifdef TAKO_EDITOR
    // ホバー中のジョイントインデックスをリセット
    hoveredJointIndex_ = -1;

    // ウィンドウタイトルにモデル名を含める
    std::string windowTitle = "[" + modelFileName_ + "] Info";
    ImGui::Begin(windowTitle.c_str());

    // アニメーション制御
    if (hasAnimation_) {
      ImGui::Text("Animation Control");
      ImGui::Separator();

      // 再生/一時停止ボタン
      if (isPaused_) {
        if (ImGui::Button(ICON_FA_PLAY "  Resume")) {
          isPaused_ = false;
        }
      }
      else {
        if (ImGui::Button(ICON_FA_PAUSE "  Pause")) {
          isPaused_ = true;
        }
      }

      // 再生速度スライダー
      ImGui::SliderFloat("Speed", &animationSpeed_, -10.0f, 100.0f, "%.2f");
      ImGui::SameLine();
      if (ImGui::Button(ICON_FA_ROTATE_LEFT "  Reset Speed")) {
        animationSpeed_ = 1.0f;
      }

      // アニメーション時間の表示
      if (!currentAnimationName_.empty() && animations_.find(currentAnimationName_) != animations_.end()) {
        float currentTime = animationTimes_[currentAnimationName_];
        float duration = animations_.at(currentAnimationName_).duration;
        ImGui::Text("Time: %.2f / %.2f", currentTime, duration);

        // プログレスバー
        float progress = currentTime / duration;
        ImGui::ProgressBar(progress, ImVec2(-1, 0));
      }

      // 全アニメーション一覧表示
      ImGui::Separator();
      ImGui::Text("Available Animations (%zu):", animations_.size());

      // スクロール可能な子ウィンドウでアニメーションリストを表示
      ImGui::BeginChild("AnimationList", ImVec2(0, 100), true);
      for (const auto& [name, animation] : animations_) {
        bool isCurrentAnimation = (name == currentAnimationName_);

        // 現在のアニメーションは異なる色で表示
        if (isCurrentAnimation) {
          ImGui::PushStyleColor(ImGuiCol_Text, GetEditorColors().success); // 緑色
        }

        // アニメーション名と長さを表示
        if (ImGui::Selectable(name.c_str(), isCurrentAnimation)) {
          SetAnimation(name, 0.3f); // クリックで切り替え
        }
        ImGui::SameLine();
        ImGui::TextDisabled("(%.2fs)", animation.duration);

        if (isCurrentAnimation) {
          ImGui::PopStyleColor();
        }
      }
      ImGui::EndChild();

      ImGui::Separator();
    }

    // メッシュ表示制御（メッシュ単位で描画 ON/OFF を切り替え）
    if (ImGui::CollapsingHeader("Mesh Visibility")) {
      ImGui::Text("Total Meshes: %zu", meshes_.size());
      if (ImGui::Button(ICON_FA_EYE "  Show All")) {
        for (auto& mesh : meshes_) mesh->SetVisible(true);
      }
      ImGui::SameLine();
      if (ImGui::Button(ICON_FA_EYE_SLASH "  Hide All")) {
        for (auto& mesh : meshes_) mesh->SetVisible(false);
      }
      ImGui::Separator();

      // スクロール可能な子ウィンドウにメッシュ一覧を表示
      ImGui::BeginChild("MeshVisibilityList", ImVec2(0, 150), true);
      for (size_t i = 0; i < meshes_.size(); ++i) {
        ImGui::PushID(static_cast<int>(i));  // 同名メッシュでも ImGui の ID が衝突しないように
        bool visible = meshes_[i]->IsVisible();
        std::string label = meshes_[i]->GetName();
        if (label.empty()) {
          label = "mesh_" + std::to_string(i);
        }
        if (UI::Checkbox(label.c_str(), &visible)) {
          meshes_[i]->SetVisible(visible);
        }
        ImGui::PopID();
      }
      ImGui::EndChild();
    }

    if (hasSkeleton_) {
      // 3D ビジュアライゼーションのトグル
      UI::Checkbox("Show 3D Skeleton", &s_showSkeletonDebug);
      ImGui::Separator();

      ImGui::Text("Total Joints: %zu", skeleton_.joints.size());
      ImGui::Text("Root Joint Index: %d", skeleton_.root);

      // 全展開/全折りたたみボタン
      if (ImGui::Button("Expand All")) {
        expandState_ = 1;  // expand all
      }
      ImGui::SameLine();
      if (ImGui::Button("Collapse All")) {
        expandState_ = 2;  // collapse all
      }
      ImGui::SameLine();
      if (ImGui::Button(ICON_FA_ROTATE_LEFT "  Reset")) {
        expandState_ = 0;  // normal
      }

      ImGui::Separator();

      // スクロール可能な子ウィンドウを作成（横スクロールバー付き）
      ImGui::BeginChild("JointHierarchy", ImVec2(0, 0), true, ImGuiWindowFlags_HorizontalScrollbar);

      // ルートジョイントから再帰的に表示
      if (skeleton_.root >= 0 && skeleton_.root < skeleton_.joints.size()) {
        DrawJointHierarchy(skeleton_.root);
      }

      ImGui::EndChild();
    }

    // ノード階層の表示（スケルトンがない場合やデバッグ用）
    if (!hasSkeleton_ || ImGui::CollapsingHeader("Node Hierarchy")) {
      ImGui::Text("Total Meshes: %zu", meshes_.size());
      ImGui::Separator();

      // スクロール可能な子ウィンドウを作成
      ImGui::BeginChild("NodeHierarchy", ImVec2(0, 300), true, ImGuiWindowFlags_HorizontalScrollbar);

      // ルートノードから再帰的に表示
      DrawNodeHierarchyImGui(rootNode_);

      ImGui::EndChild();
    }

    ImGui::End();
#endif
  }

  void Model::DrawJointHierarchy(int32_t jointIndex, int depth)
  {
#ifdef TAKO_EDITOR
    if (jointIndex < 0 || jointIndex >= skeleton_.joints.size()) return;

    const Joint& joint = skeleton_.joints[jointIndex];

    // ジョイントタイプを判定
    bool isRoot = (jointIndex == skeleton_.root);
    bool isLeaf = joint.childrenIndex.empty();

    // アイコンと色の設定
    const char* icon = isRoot ? "[ROOT]" : (isLeaf ? "[LEAF]" : "");
    ImVec4 textColor = isRoot ? GetEditorColors().success :  // 緑
      isLeaf ? ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled) :  // 灰色
      ImGui::GetStyleColorVec4(ImGuiCol_Text);   // 白

    // 階層に応じたインデントを適用（固定の小さめの値を使用）
    const float indentAmount = 12.0f;
    ImGui::Indent(indentAmount * depth);

    // 展開状態を設定
    if (expandState_ == 1)  // expand all
    {
      ImGui::SetNextItemOpen(true, ImGuiCond_Always);
    }
    else if (expandState_ == 2)  // collapse all
    {
      ImGui::SetNextItemOpen(false, ImGuiCond_Always);
    }

    // ツリーノードの表示
    ImGui::PushStyleColor(ImGuiCol_Text, textColor);
    bool nodeOpen = ImGui::TreeNode((void*)(intptr_t)jointIndex, "%s %s [%d]",
      icon, joint.name.c_str(), joint.index);
    ImGui::PopStyleColor();

    // ツリーノードがホバーされているかチェック
    if (ImGui::IsItemHovered()) {
      hoveredJointIndex_ = jointIndex;
    }

    // ノードが開いている場合、詳細情報を表示
    if (nodeOpen) {
      ImGui::Indent();

      // 親子関係の情報
      ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
      if (joint.parentIndex.has_value()) {
        const Joint& parentJoint = skeleton_.joints[*joint.parentIndex];
        ImGui::Text("Parent: %s [%d]", parentJoint.name.c_str(), *joint.parentIndex);
      }
      else {
        ImGui::Text("Parent: None (Root)");
      }
      ImGui::Text("Children: %zu", joint.childrenIndex.size());

      // 位置情報をコンパクトに表示
      Vector3 position = {
        joint.skeletonSpaceMatrix.m[3][0],
        joint.skeletonSpaceMatrix.m[3][1],
        joint.skeletonSpaceMatrix.m[3][2]
      };
      ImGui::Text("Pos: (%.2f, %.2f, %.2f)", position.x, position.y, position.z);
      ImGui::PopStyleColor();

      // ホバー時に詳細情報をツールチップで表示
      if (ImGui::IsItemHovered()) {
        ImGui::BeginTooltip();
        ImGui::Text("Joint Details:");
        ImGui::Separator();
        ImGui::Text("Index: %d", joint.index);
        ImGui::Text("Name: %s", joint.name.c_str());
        ImGui::Text("Position: (%.4f, %.4f, %.4f)", position.x, position.y, position.z);
        if (!joint.childrenIndex.empty()) {
          ImGui::Text("Child Indices:");
          for (int32_t childIdx : joint.childrenIndex) {
            ImGui::Text("  - [%d] %s", childIdx, skeleton_.joints[childIdx].name.c_str());
          }
        }
        ImGui::EndTooltip();
      }

      ImGui::Unindent();

      // 子ジョイントを再帰的に表示
      for (int32_t childIndex : joint.childrenIndex) {
        DrawJointHierarchy(childIndex, depth + 1);
      }

      ImGui::TreePop();
    }

    // インデントを元に戻す
    ImGui::Unindent(indentAmount * depth);
#endif
  }

  void Model::DrawNodeHierarchyImGui(const Node& node, int depth)
  {
#ifdef TAKO_EDITOR
    // インデント量の設定
    const float indentAmount = 12.0f;
    ImGui::Indent(indentAmount * depth);

    // 現在のアニメーション情報を取得
    bool hasNodeAnimation = false;
    if (hasAnimation_ && !currentAnimationName_.empty() && animations_.find(currentAnimationName_) != animations_.end()) {
      const Animation& currentAnimation = animations_.at(currentAnimationName_);
      hasNodeAnimation = currentAnimation.nodeAnimations.find(node.name) != currentAnimation.nodeAnimations.end();
    }

    // アニメーションがあるノードは緑色、ないノードは白色
    ImVec4 textColor = hasNodeAnimation ? GetEditorColors().success : ImGui::GetStyleColorVec4(ImGuiCol_Text);

    // メッシュ情報の表示
    std::string meshInfo = "";
    if (!node.meshIndices.empty()) {
      meshInfo = " [Meshes:";
      for (size_t i = 0; i < node.meshIndices.size(); ++i) {
        if (i > 0) meshInfo += ",";
        meshInfo += std::to_string(node.meshIndices[i]);
      }
      meshInfo += "]";
    }

    // ツリーノードの表示
    ImGui::PushStyleColor(ImGuiCol_Text, textColor);
    bool nodeOpen = ImGui::TreeNode(node.name.c_str(), "%s%s%s",
      node.name.c_str(),
      meshInfo.c_str(),
      hasNodeAnimation ? " [ANIM]" : "");
    ImGui::PopStyleColor();

    // ノードが開いている場合、詳細情報を表示
    if (nodeOpen) {
      ImGui::Indent();

      // Transform 情報を表示
      ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
      ImGui::Text("Transform:");
      ImGui::Text("  Translate: (%.3f, %.3f, %.3f)",
        node.transform.translate.x, node.transform.translate.y, node.transform.translate.z);
      ImGui::Text("  Rotate: (%.3f, %.3f, %.3f, %.3f)",
        node.transform.rotate.x, node.transform.rotate.y, node.transform.rotate.z, node.transform.rotate.w);
      ImGui::Text("  Scale: (%.3f, %.3f, %.3f)",
        node.transform.scale.x, node.transform.scale.y, node.transform.scale.z);

      // LocalMatrix の位置部分を表示（アニメーション適用後の値）
      Vector3 matrixPos = {
        node.localMatrix.m[3][0],
        node.localMatrix.m[3][1],
        node.localMatrix.m[3][2]
      };
      ImGui::Text("LocalMatrix Position: (%.3f, %.3f, %.3f)", matrixPos.x, matrixPos.y, matrixPos.z);

      // メッシュインデックスの詳細
      if (!node.meshIndices.empty()) {
        ImGui::Text("Mesh Indices: %zu", node.meshIndices.size());
        for (int meshIdx : node.meshIndices) {
          ImGui::Text("  - Mesh[%d]", meshIdx);
        }
      }

      // 子ノード数
      ImGui::Text("Children: %zu", node.children.size());
      ImGui::PopStyleColor();

      // ホバー時に詳細情報をツールチップで表示
      if (ImGui::IsItemHovered()) {
        ImGui::BeginTooltip();
        ImGui::Text("Node Details:");
        ImGui::Separator();
        ImGui::Text("Name: %s", node.name.c_str());
        ImGui::Text("Has Animation: %s", hasNodeAnimation ? "Yes" : "No");
        ImGui::Text("Mesh Count: %zu", node.meshIndices.size());
        ImGui::Text("Children Count: %zu", node.children.size());
        ImGui::EndTooltip();
      }

      ImGui::Unindent();

      // 子ノードを再帰的に表示
      for (const Node& child : node.children) {
        DrawNodeHierarchyImGui(child, depth + 1);
      }

      ImGui::TreePop();
    }

    // インデントを元に戻す
    ImGui::Unindent(indentAmount * depth);
#endif
  }

  void Model::LoadAnimationFile(const std::string& directoryPath, const std::string& fileName)
  {
    NamedAnimations loaded = ReadAnimations(directoryPath + "/" + fileName);
    if (loaded.empty()) {
      hasAnimation_ = false;
      return;
    }

    for (auto& [name, animation] : loaded) {
      animations_[name]            = std::move(animation);
      animationTimes_[name]        = 0.0f;
      animationLoopSettings_[name] = true;
      animationFinished_[name]     = false;
    }

    // 最初に流すのは、名前順で先頭の物
    currentAnimationName_ = animations_.begin()->first;
  }

  void Model::SetAnimationFiles(const std::vector<std::string>& files)
  {
    // ponytail: 書き出し直したファイルは、エディタを開き直すまで古いまま（モデルを持つ ModelManager と同じ）。要るなら更新時刻で読み直す
    static std::unordered_map<std::string, NamedAnimations> cache;

    for (const std::string& name : externalAnimationNames_) {
      animations_.erase(name);
      animationTimes_.erase(name);
      animationLoopSettings_.erase(name);
      animationFinished_.erase(name);
    }
    externalAnimationNames_.clear();

    // エンジンのモデルでも、ファイルはゲームのモデルのフォルダーから探す（アセットの欄の値がそこからのパスのため）
    const std::string directory = modelBasic_->GetDirectoryFolderName() + "/" + modelBasic_->GetModelFolderName() + "/";
    for (const std::string& file : files) {
      if (file.empty()) {
        continue;
      }
      auto cached = cache.find(file);
      if (cached == cache.end()) {
        NamedAnimations loaded = ReadAnimations(directory + file);
        // 読めなかったファイルは覚えない（後から置かれたら読めるように）
        if (loaded.empty()) {
          continue;
        }
        // 書き出しの既定の名前はファイルをまたいで重なりやすいので、1 つだけ入ったファイルはファイル名で呼ぶ
        if (loaded.size() == 1) {
          loaded.front().first = FileStem(file);
        }
        cached = cache.emplace(file, std::move(loaded)).first;
      }

      for (const auto& [name, animation] : cached->second) {
        if (!animations_.emplace(name, animation).second) {
          Warn("Animation '" + name + "' in " + file + " was skipped: model '" + modelFileName_ + "' already has an animation of that name");
          continue;
        }
        animationTimes_[name] = 0.0f;
        externalAnimationNames_.push_back(name);

        const bool movesNoJoint = std::ranges::none_of(animation.nodeAnimations, [&](const auto& channel) { return skeleton_.jointMap.contains(channel.first); });
        if (hasSkeleton_ && movesNoJoint) {
          Warn("Animation '" + name + "' in " + file + " moves no bone of model '" + modelFileName_ + "' (the bone names do not match)");
        }
      }
    }

    hasAnimation_ = !animations_.empty();
    if (!animations_.contains(currentAnimationName_)) {
      currentAnimationName_ = hasAnimation_ ? animations_.begin()->first : std::string();
      isTransitioning_      = false;
    }
  }

  void Model::PrepareSkinning()
  {
    // スケルトンやアニメーションがない場合は何もしない
    if (!hasSkeleton_) {
      return;
    }

    // アニメーションがある場合のみ時間を更新
    if (hasAnimation_ && !currentAnimationName_.empty() && animationTimes_.find(currentAnimationName_) != animationTimes_.end()) {
      // アニメーションの適用（ポーズの更新）
      UpdateSkeletonAnimation(animationTimes_[currentAnimationName_]);
    }

    // スケルトン行列の更新
    UpdateSkeleton();

    // パレット（ボーン変換行列）の更新
    for (size_t jointIndex = 0; jointIndex < skeleton_.joints.size(); ++jointIndex) {
      // InverseBindMatrix（初期ポーズの逆行列）* 現在のスケルトン空間行列
      mappedPalette_[jointIndex].skeletonSpaceMat =
        inverseBindMatrices_[jointIndex] * skeleton_.joints[jointIndex].skeletonSpaceMatrix;

      // 法線変換用の逆転置行列も計算
      Matrix4x4 normalMatrix = Mat4x4::Transpose(Mat4x4::Inverse(mappedPalette_[jointIndex].skeletonSpaceMat));
      mappedPalette_[jointIndex].skeletonSpaceMatrixInvTransposeMat = normalMatrix;
    }
    isPoseApplied_ = true;

    // UAV バリアを設定
    for (auto& mesh : meshes_) {
      if (mesh->HasSkinning()) {
        dx12_->GetContext().UavBarrier(mesh->GetUAVVertexResource());
      }
    }
  }

  void Model::ExecuteSkinning()
  {
    // スケルトンがない場合は何もしない
    if (!hasSkeleton_) {
      return;
    }

    // ComputeShader の設定
    modelBasic_->SetSkinningCSSetting();

    // 共有パレット（ボーン行列）の SRV を設定
    dx12_->GetContext().Compute().BindSRV("gMatrixPalette"_id, paletteSrvIndex_);

    // 各メッシュごとにスキニング計算を実行
    for (auto& mesh : meshes_) {
      // メッシュがスキニングを使用しない場合はスキップ
      if (!mesh->HasSkinning()) {
        continue;
      }

      // スキニング計算を実行
      mesh->SkinningCompute();
    }
  }

  void Model::InitializeJointBounds()
  {
    jointBounds_.assign(skeleton_.joints.size(), std::nullopt);
    for (size_t meshIndex = 0; meshIndex < meshes_.size() && meshIndex < meshSkinClusterData_.size(); ++meshIndex) {
      const std::vector<VertexData>& vertices = meshes_[meshIndex]->GetVertices();
      for (const auto& [jointName, weightData] : meshSkinClusterData_[meshIndex].skinClusterData) {
        const auto joint = skeleton_.jointMap.find(jointName);
        if (joint == skeleton_.jointMap.end()) {
          continue;
        }
        // パレットが使うのと同じ逆バインド行列で、頂点をボーンのローカルへ移す
        const Matrix4x4& toJoint = inverseBindMatrices_[joint->second];
        for (const VertexWeightData& weight : weightData.vertexWeights) {
          if (weight.weight <= 0.0f || weight.vertexIndex >= vertices.size()) {
            continue;
          }
          const Vector4& position = vertices[weight.vertexIndex].position;
          const Vector3  local    = Mat4x4::Transform(toJoint, Vector3{ position.x, position.y, position.z });
          Extend(jointBounds_[joint->second], { local, local });
        }
      }
    }
  }

  std::optional<AABB> Model::GetPoseBounds() const
  {
    if (!isPoseApplied_) {
      return std::nullopt;
    }

    // スキニングした頂点は、影響を受ける各ボーンで動かした位置をウェイトで混ぜた点。
    // 各ボーンで動かした位置は、そのボーンの箱を今の行列で移した中にあるので、混ぜた点も、移した箱を全部囲む箱に入る
    std::optional<AABB> bounds;
    for (size_t jointIndex = 0; jointIndex < skeleton_.joints.size(); ++jointIndex) {
      if (!jointBounds_[jointIndex]) {
        continue;
      }
      const AABB&   local  = *jointBounds_[jointIndex];
      const auto&   m      = skeleton_.joints[jointIndex].skeletonSpaceMatrix.m;
      const Vector3 center = Mat4x4::Transform(skeleton_.joints[jointIndex].skeletonSpaceMatrix, (local.min + local.max) * 0.5f);
      const Vector3 half   = (local.max - local.min) * 0.5f;
      // 回した箱を囲む軸平行の箱の幅は、各軸の幅に行列の成分の絶対値を掛けて足した値
      const Vector3 extent{
        half.x * std::abs(m[0][0]) + half.y * std::abs(m[1][0]) + half.z * std::abs(m[2][0]),
        half.x * std::abs(m[0][1]) + half.y * std::abs(m[1][1]) + half.z * std::abs(m[2][1]),
        half.x * std::abs(m[0][2]) + half.y * std::abs(m[1][2]) + half.z * std::abs(m[2][2]),
      };
      Extend(bounds, { center - extent, center + extent });
    }
    return bounds;
  }

  void Model::InitializeMatrixPalette() {
    // スケルトンがない場合は何もしない
    if (!hasSkeleton_) {
      return;
    }

    // 1. インバースバインドマトリクスの準備
    inverseBindMatrices_.resize(skeleton_.joints.size());

    // すべての行列を単位行列で初期化
    for (size_t i = 0; i < inverseBindMatrices_.size(); ++i) {
      inverseBindMatrices_[i] = Mat4x4::MakeIdentity();
    }

    // 各ジョイントに対応するインバースバインドマトリクスを設定
    for (const auto& [jointName, jointWeightData] : skinClusterData_) {
      auto it = skeleton_.jointMap.find(jointName);
      if (it != skeleton_.jointMap.end()) {
        int32_t jointIndex = it->second;
        if (jointIndex < static_cast<int32_t>(inverseBindMatrices_.size())) {
          inverseBindMatrices_[jointIndex] = jointWeightData.inverseBindMatrix;
        }
      }
    }

    // 2. パレットリソースの作成
    DX12Basic* dx12 = dx12_;
    UINT paletteSize = static_cast<UINT>(sizeof(WellForGPU) * skeleton_.joints.size());

    // パレットバッファの生成
    paletteResource_ = dx12->MakeBufferResource(paletteSize);

    // パレットバッファをマップ
    WellForGPU* mappedData = nullptr;
    paletteResource_->Map(0, nullptr, reinterpret_cast<void**>(&mappedData));
    mappedPalette_ = std::span<WellForGPU>(mappedData, skeleton_.joints.size());

    // 初期状態の設定（単位行列）
    for (size_t i = 0; i < skeleton_.joints.size(); ++i) {
      mappedPalette_[i].skeletonSpaceMat = Mat4x4::MakeIdentity();
      mappedPalette_[i].skeletonSpaceMatrixInvTransposeMat = Mat4x4::MakeIdentity();
    }

    // 3. パレットの SRV を作成
    SrvManager* srvManager = SrvManager::GetInstance();
    paletteSrvIndex_ = srvManager->Allocate();
    srvManager->CreateSRVForStructuredBuffer(
      paletteSrvIndex_,
      paletteResource_.Get(),
      static_cast<UINT>(skeleton_.joints.size()),
      sizeof(WellForGPU)
    );
  }

  int32_t Model::CreateJoint(const Node& node, const std::optional<int32_t>& parentIndex, std::vector<Joint>& joints)
  {
    Joint joint;
    joint.name = node.name;
    joint.localMatrix = node.localMatrix;
    joint.skeletonSpaceMatrix = Mat4x4::MakeIdentity();
    joint.transform = node.transform;
    joint.index = static_cast<int32_t>(joints.size());
    joint.parentIndex = parentIndex;
    joints.push_back(joint);

    for (const Node& child : node.children) {
      int32_t childIndex = CreateJoint(child, joint.index, joints);
      joints[joint.index].childrenIndex.push_back(childIndex);
    }

    return joint.index;
  }

  Skeleton Model::CreateSkeleton(const Node& rootNode)
  {
    Skeleton skeleton;
    skeleton.root = CreateJoint(rootNode, {}, skeleton.joints);

    // 名前と index のマップを作る
    for (const Joint& joint : skeleton.joints) {
      skeleton.jointMap.emplace(joint.name, joint.index);
    }

    UpdateSkeleton();

    return skeleton;
  }

  Node Model::ReadNode(aiNode* node)
  {
    Node result;

    aiVector3D scale, position;
    aiQuaternion rotate;
    node->mTransformation.Decompose(scale, rotate, position);

    result.transform.scale = { scale.x, scale.y, scale.z };
    result.transform.rotate = { rotate.x, -rotate.y, -rotate.z, rotate.w };         // 右手系から左手系に変換
    result.transform.translate = { -position.x, position.y, position.z };           // x 軸を反転

    result.localMatrix = Mat4x4::MakeAffine(
      result.transform.scale, result.transform.rotate, result.transform.translate);

    result.name = node->mName.C_Str();

    // メッシュインデックスの読み込み
    result.meshIndices.resize(node->mNumMeshes);
    for (uint32_t i = 0; i < node->mNumMeshes; i++) {
      result.meshIndices[i] = node->mMeshes[i];
    }

    result.children.resize(node->mNumChildren);

    for (uint32_t childIndex = 0; childIndex < node->mNumChildren; ++childIndex) {
      result.children[childIndex] = ReadNode(node->mChildren[childIndex]);
    }

    return result;
  }

  void Model::UpdateAnimation(float deltaTime)
  {
    if (!hasAnimation_ || animations_.empty() || currentAnimationName_.empty()) {
      return;
    }

    // 遷移中の処理
    if (isTransitioning_) {
      transitionTime_ += deltaTime;

      // 遷移完了チェック
      if (transitionTime_ >= transitionDuration_) {
        isTransitioning_ = false;
        transitionTime_ = 0.0f;
        transitionDuration_ = 0.0f;
      }
    }

    // 現在のアニメーションの時間を更新
    float& animTime = animationTimes_[currentAnimationName_];
    animTime += deltaTime;

    // ループ設定を確認
    bool shouldLoop = true;  // デフォルトはループする
    auto loopIt = animationLoopSettings_.find(currentAnimationName_);
    if (loopIt != animationLoopSettings_.end()) {
      shouldLoop = loopIt->second;
    }

    // ループ処理または終了処理
    float duration = animations_[currentAnimationName_].duration;
    if (shouldLoop) {
      // ループする場合は時間をリセット（キーが 1 つだけのポーズは長さが 0 で、fmod が NaN になる）
      animTime = duration > 0.0f ? std::fmod(animTime, duration) : 0.0f;
      animationFinished_[currentAnimationName_] = false;
    }
    else {
      // ループしない場合は最大値でクランプ
      if (animTime >= duration) {
        animTime = duration;
        animationFinished_[currentAnimationName_] = true;
      }
      else {
        animationFinished_[currentAnimationName_] = false;
      }
    }
  }

  void Model::UpdateNodeHierarchyAnimation(Node& node, float time)
  {
    if (!hasAnimation_ || animations_.empty() || currentAnimationName_.empty()) {
      return;
    }

    // 現在のアニメーションを取得
    const Animation& currentAnimation = animations_[currentAnimationName_];

    // このノードのアニメーションを検索
    if (auto it = currentAnimation.nodeAnimations.find(node.name); it != currentAnimation.nodeAnimations.end()) {
      const NodeAnimation& nodeAnimation = it->second;

      Vector3 translate = CalcKeyFrameValue(nodeAnimation.translate.keyFrames, time);
      Quaternion rotate = CalcKeyFrameValue(nodeAnimation.rotate.keyFrames, time);
      Vector3 scale = CalcKeyFrameValue(nodeAnimation.scale.keyFrames, time);

      // 遷移中の補間処理
      if (isTransitioning_ && previousPose_.nodeTransforms.find(node.name) != previousPose_.nodeTransforms.end()) {
        float t = transitionTime_ / transitionDuration_;
        t = std::min(t, 1.0f);  // 0〜1にクランプ

        const QuatTransform& prevTransform = previousPose_.nodeTransforms[node.name];

        // 前のポーズから現在のアニメーションへ補間
        translate = Vec3::Lerp(prevTransform.translate, translate, t);
        rotate = Quat::Slerp(prevTransform.rotate, rotate, t);
        scale = Vec3::Lerp(prevTransform.scale, scale, t);
      }

      // ローカル変換行列を更新
      node.transform.translate = translate;
      node.transform.rotate = rotate;
      node.transform.scale = scale;
      node.localMatrix = Mat4x4::MakeAffine(scale, rotate, translate);
    }

    // 子ノードも再帰的に更新
    for (Node& child : node.children) {
      UpdateNodeHierarchyAnimation(child, time);
    }
  }

  void Model::UpdateSkeleton()
  {
    for (Joint& joint : skeleton_.joints) {
      joint.localMatrix = Mat4x4::MakeAffine(joint.transform.scale, joint.transform.rotate, joint.transform.translate);

      if (joint.parentIndex) {
        joint.skeletonSpaceMatrix = joint.localMatrix * skeleton_.joints[*joint.parentIndex].skeletonSpaceMatrix; // 親のスケルトン空間行列を累積
      }
      else {
        joint.skeletonSpaceMatrix = joint.localMatrix;
      }
    }
  }

  void Model::UpdateSkeletonAnimation(float time)
  {
    if (!hasAnimation_ || animations_.empty() || currentAnimationName_.empty()) {
      return;
    }

    // 現在のアニメーションを取得
    const Animation& currentAnimation = animations_[currentAnimationName_];

    for (Joint& joint : skeleton_.joints) {
      if (auto it = currentAnimation.nodeAnimations.find(joint.name); it != currentAnimation.nodeAnimations.end()) {
        const NodeAnimation& rootAnimetion = (*it).second;

        Vector3 translate = CalcKeyFrameValue(rootAnimetion.translate.keyFrames, time);
        Quaternion rotate = CalcKeyFrameValue(rootAnimetion.rotate.keyFrames, time);
        Vector3 scale = CalcKeyFrameValue(rootAnimetion.scale.keyFrames, time);

        // 遷移中の補間処理
        if (isTransitioning_ && previousPose_.jointTransforms.find(joint.name) != previousPose_.jointTransforms.end()) {
          float t = transitionTime_ / transitionDuration_;
          t = std::min(t, 1.0f);  // 0〜1にクランプ

          const QuatTransform& prevTransform = previousPose_.jointTransforms[joint.name];

          // 前のポーズから現在のアニメーションへ補間
          translate = Vec3::Lerp(prevTransform.translate, translate, t);
          rotate = Quat::Slerp(prevTransform.rotate, rotate, t);
          scale = Vec3::Lerp(prevTransform.scale, scale, t);
        }

        // ジョイントのトランスフォームを更新
        joint.transform.translate = translate;
        joint.transform.rotate = rotate;
        joint.transform.scale = scale;
      }
    }
  }

  void Model::ReleaseSkinningSRVIndex()
  {
    // パレット SRV の解放
    if (paletteSrvIndex_ != 0) {
      // アロケートされているか確認してから解放
      if (SrvManager::GetInstance()->IsAllocated(paletteSrvIndex_)) {
        SrvManager::GetInstance()->Free(paletteSrvIndex_);
      }
      paletteSrvIndex_ = 0;
    }
  }

  Vector3 Model::CalcKeyFrameValue(const std::vector<KeyFrameVector3>& keyFrames, float time)
  {
    assert(!keyFrames.empty());
    if (keyFrames.size() == 1 || time <= keyFrames[0].time) {
      return keyFrames[0].value;
    }

    for (uint32_t keyIndex = 0; keyIndex < keyFrames.size() - 1; ++keyIndex) {
      uint32_t nextKeyIndex = keyIndex + 1;
      if (keyFrames[keyIndex].time <= time && time <= keyFrames[nextKeyIndex].time) {
        float t = (time - keyFrames[keyIndex].time) / (keyFrames[nextKeyIndex].time - keyFrames[keyIndex].time);
        return Vec3::Lerp(keyFrames[keyIndex].value, keyFrames[nextKeyIndex].value, t);
      }
    }

    return (*keyFrames.rbegin()).value;
  }

  Quaternion Model::CalcKeyFrameValue(const std::vector<KeyFrameQuaternion>& keyFrames, float time)
  {
    assert(!keyFrames.empty());
    if (keyFrames.size() == 1 || time <= keyFrames[0].time) {
      return keyFrames[0].value;
    }

    for (uint32_t keyIndex = 0; keyIndex < keyFrames.size() - 1; ++keyIndex) {
      uint32_t nextKeyIndex = keyIndex + 1;
      if (keyFrames[keyIndex].time <= time && time <= keyFrames[nextKeyIndex].time) {
        float t = (time - keyFrames[keyIndex].time) / (keyFrames[nextKeyIndex].time - keyFrames[keyIndex].time);
        return Quat::Slerp(keyFrames[keyIndex].value, keyFrames[nextKeyIndex].value, t);
      }
    }

    return (*keyFrames.rbegin()).value;
  }

  // アニメーション制御メソッドの実装
  void Model::SetAnimation(const std::string& animationName)
  {
    if (animations_.find(animationName) != animations_.end()) {
      currentAnimationName_ = animationName;
      animationTimes_[animationName] = 0.0f;  // アニメーション時間をリセット
      animationFinished_[animationName] = false;  // 終了フラグをリセット
      isTransitioning_ = false;  // 即座に切り替えるため遷移フラグをオフ
    }
    else {
#ifdef  TAKO_EDITOR
      DebugUIManager::GetInstance()->AddLog(
        "Warning: Animation '" + animationName + "' not found in model '" + modelFileName_ + "'",
        DebugUIManager::LogType::Warning);
#endif
    }
  }

  void Model::SetAnimation(const std::string& animationName, float transitionDuration)
  {
    if (animations_.find(animationName) != animations_.end()) {
      // 同じアニメーションへの遷移は無視
      if (currentAnimationName_ == animationName) {
        return;
      }

      // 現在のポーズを保存
      SaveCurrentPose();

      // 遷移設定
      currentAnimationName_ = animationName;
      animationTimes_[animationName] = 0.0f;  // アニメーション時間をリセット
      animationFinished_[animationName] = false;  // 終了フラグをリセット
      transitionDuration_ = transitionDuration;
      transitionTime_ = 0.0f;
      isTransitioning_ = true;
    }
    else {
#ifdef  TAKO_EDITOR
      DebugUIManager::GetInstance()->AddLog(
        "Warning: Animation '" + animationName + "' not found in model '" + modelFileName_ + "'",
        DebugUIManager::LogType::Warning);
#endif
    }
  }

  std::vector<std::string> Model::GetAnimationNames() const
  {
    std::vector<std::string> names;
    names.reserve(animations_.size());

    for (const auto& [name, animation] : animations_) {
      names.push_back(name);
    }

    return names;
  }

  void Model::SetAnimationLoop(const std::string& animationName, bool loop)
  {
    // アニメーションが存在する場合のみ設定
    if (animations_.find(animationName) != animations_.end()) {
      animationLoopSettings_[animationName] = loop;

      // ループしない設定の場合、終了フラグを初期化
      if (!loop) {
        animationFinished_[animationName] = false;
      }
    }
  }

  bool Model::IsAnimationLooping(const std::string& animationName) const
  {
    // 設定がない場合はデフォルトでループする
    auto it = animationLoopSettings_.find(animationName);
    if (it != animationLoopSettings_.end()) {
      return it->second;
    }
    return true;  // デフォルトはループ
  }

  bool Model::IsAnimationFinished(const std::string& animationName) const
  {
    // 終了フラグを確認
    auto it = animationFinished_.find(animationName);
    if (it != animationFinished_.end()) {
      return it->second;
    }
    return false;  // デフォルトは未終了
  }

  void Model::SetAnimationTime(float time)
  {
    const auto it = animations_.find(currentAnimationName_);
    if (it == animations_.end()) {
      return;
    }
    animationTimes_[currentAnimationName_]    = std::clamp(time, 0.0f, it->second.duration);
    animationFinished_[currentAnimationName_] = false;
    isTransitioning_                          = false;
  }

  float Model::GetAnimationTime() const
  {
    const auto it = animationTimes_.find(currentAnimationName_);
    return it != animationTimes_.end() ? it->second : 0.0f;
  }

  float Model::GetAnimationDuration() const
  {
    const auto it = animations_.find(currentAnimationName_);
    return it != animations_.end() ? it->second.duration : 0.0f;
  }

  void Model::SaveCurrentPose()
  {
    // 前回のポーズをクリア
    previousPose_.nodeTransforms.clear();
    previousPose_.jointTransforms.clear();

    // ノードベースアニメーションの場合
    SaveNodePose(rootNode_);

    // スケルトンアニメーションの場合
    if (hasSkeleton_) {
      for (const auto& joint : skeleton_.joints) {
        previousPose_.jointTransforms[joint.name] = joint.transform;
      }
    }
  }

  void Model::SaveNodePose(const Node& node)
  {
    // 現在のノードのトランスフォームを保存
    previousPose_.nodeTransforms[node.name] = node.transform;

    // 子ノードも再帰的に保存
    for (const auto& child : node.children) {
      SaveNodePose(child);
    }
  }

} // namespace Tako