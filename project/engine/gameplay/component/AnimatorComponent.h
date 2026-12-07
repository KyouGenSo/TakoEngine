#pragma once
#include "Component.h"

#include <string>
#include <vector>

namespace Tako {

  class Model;

  /// <summary>
  /// 同じ Actor の MeshComponent のモデルを動かす。AnimationClip（Animation Editor で作るもの）は Play 中に再生し、
  /// スケルタルアニメーション（モデルに入っている物と、Animation Files の物）は Edit 中も名前で切り替える
  /// </summary>
  TCLASS(DisplayName = "Animator")
  class TAKO_API AnimatorComponent : public Component {
    GENERATED_BODY()

  public: //メンバー関数
    /// <summary>
    /// 他のコンポーネントやスクリプトの BeginPlay が Animation Files の名前で切り替えられるように、最初の描画を待たずにモデルへ渡す
    /// </summary>
    void Awake() override;

    void BeginPlay() override;

    void EndPlay() override;

    /// <summary>
    /// Edit 中に欄やモデルが変わったら、モデルへ渡し直す
    /// </summary>
    void Draw() override;

#ifdef TAKO_EDITOR
    /// <summary>
    /// スケルタルアニメーションを選ぶ欄と、確認用の再生の操作（モデルを動かすだけで、保存しない）
    /// </summary>
    bool DrawCustomImGui() override;
#endif

  private: //非公開関数
    /// <summary>
    /// Animation Files・スケルタルアニメーションの名前・モデルのどれかが変わっていれば、モデルに渡す
    /// </summary>
    void ApplySkeletalAnimation();

  private: //メンバー変数
    TPROPERTY(Edit, Category = "Animation Clip", Tooltip = "ループするかはクリップの設定", Asset = "AnimationClip")
    std::string              clip_;
    TPROPERTY(Edit, Category = "Animation Clip")
    bool                     playOnStart_       = true;
    TPROPERTY(Edit, Category = "Animation Clip", ClampMin = 0, Speed = 0.01)
    float                    speed_             = 1.0f;
    TPROPERTY(Edit, Category = "Skeletal Animation", Tooltip = "アニメーションだけの glTF（resources/Model/ の下に置く）。骨の名前がモデルと同じ物", Asset = "ModelAnimation")
    std::vector<std::string> animationFiles_;
    TPROPERTY()
    std::string              skeletalAnimation_;  ///< モデルに入っている物か Animation Files の物の名前。空なら変えない

    const Model*             appliedModel_      = nullptr;
    std::vector<std::string> appliedFiles_;
    std::string              appliedSkeletal_;
  };

} // namespace Tako
