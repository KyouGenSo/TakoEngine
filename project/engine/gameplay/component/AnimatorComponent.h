#pragma once
#include "Component.h"

#include "AnimationPlayer.h"

#include <string>
#include <vector>

namespace Tako {

  class Model;

  /// <summary>
  /// 同じ Actor の MeshComponent のモデルを動かす。AnimationClip（Animation Editor で作るもの）は Play 中に再生し、
  /// スケルタルアニメーション（モデルに入っている物と、Animation Files の物）は Edit 中も名前で切り替える。
  /// スクリプトからは下の関数で操作する（Mesh やモデルが無ければ、入れる関数は何もせず、読む関数は false・0・空を返す）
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

    /// <summary>
    /// スケルタルアニメーションを名前で切り替える（Inspector の Animation の欄は変えない）。スクリプトの Awake からも呼べる
    /// </summary>
    /// <param name="name">モデルに入っている物か、Animation Files の物の名前。無い名前は切り替えない</param>
    /// <param name="transitionSeconds">前のポーズからつなぐ秒数。0 以下なら、すぐ頭から流す。正のときは、同じ名前を流している間は何もしない</param>
    void PlayAnimation(const std::string& name, float transitionSeconds = 0.0f);

    /// <summary>
    /// AnimationClip をモデルに最初から再生する。見つからなければ再生しない
    /// </summary>
    void PlayClip(const std::string& clip, const AnimationPlayer::PlayOptions& options = {});

    void StopClip(const std::string& clip);

    void StopAllClips();

    //============================================================
    //Setter
    //============================================================
    /// <summary>
    /// name のスケルタルアニメーションをループさせるか（既定はループ。シーンには保存されない）
    /// </summary>
    void SetAnimationLoop(const std::string& name, bool loop);

    /// <summary>
    /// スケルタルアニメーションの速さの倍率（Inspector の Speed は AnimationClip 用の別の値）
    /// </summary>
    void SetAnimationSpeed(float speed);

    void SetAnimationPaused(bool paused);

    /// <summary>
    /// 今のスケルタルアニメーションの再生位置（秒）を決める。0 から長さまでに収める
    /// </summary>
    void SetAnimationTime(float seconds);

    //============================================================
    //Getter
    //============================================================
    /// <summary>
    /// 今流れているスケルタルアニメーションの名前（無ければ空）
    /// </summary>
    const std::string& GetCurrentAnimation() const;

    std::vector<std::string> GetAnimationNames() const;

    /// <summary>
    /// 今のスケルタルアニメーションが最後まで流れたか（ループする物は false のまま）
    /// </summary>
    bool IsAnimationFinished() const;

    bool IsAnimationLooping(const std::string& name) const;

    float GetAnimationSpeed() const;

    bool IsAnimationPaused() const;

    float GetAnimationTime() const;

    float GetAnimationDuration() const;

    /// <summary>
    /// clip を再生中か（1 回だけのクリップは、最後まで進んだら false）
    /// </summary>
    bool IsClipPlaying(const std::string& clip) const;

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
