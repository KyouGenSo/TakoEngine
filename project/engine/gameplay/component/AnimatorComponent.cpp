#include "AnimatorComponent.h"
#include "Actor.h"
#include "MeshComponent.h"
#include "Model.h"
#include "Object3d.h"

#ifdef TAKO_EDITOR
#include "EditorUI.h"
#include "imgui.h"
#endif

namespace Tako {

  namespace {

    Object3d* FindTarget(const Actor& owner)
    {
      MeshComponent* mesh = owner.GetComponent<MeshComponent>();
      return mesh ? mesh->GetObject3d() : nullptr;
    }

    Model* FindModel(const Actor& owner)
    {
      const Object3d* target = FindTarget(owner);
      return target ? target->GetModel() : nullptr;
    }

  } // namespace

  void AnimatorComponent::Awake()
  {
    ApplySkeletalAnimation();
  }

  void AnimatorComponent::BeginPlay()
  {
    if (playOnStart_ && !clip_.empty()) {
      PlayClip(clip_, { .speed = speed_ });
    }
  }

  void AnimatorComponent::EndPlay()
  {
    StopAllClips();
  }

  void AnimatorComponent::Draw()
  {
    ApplySkeletalAnimation();
  }

  void AnimatorComponent::ApplySkeletalAnimation()
  {
    Model* model = FindModel(*GetOwner());
    if (!model) {
      return;
    }
    // MeshComponent がモデルを読み直すと別の Model になるので、そのたびに渡し直す
    const bool filesChanged = model != appliedModel_ || animationFiles_ != appliedFiles_;
    if (filesChanged) {
      model->SetAnimationFiles(animationFiles_);
      appliedFiles_ = animationFiles_;
    }
    // ファイルを足して初めて見つかる名前があるので、ファイルが変わったときも渡し直す
    if (filesChanged || skeletalAnimation_ != appliedSkeletal_) {
      if (!skeletalAnimation_.empty() && model->HasAnimation()) {
        model->SetAnimation(skeletalAnimation_);
      }
      appliedSkeletal_ = skeletalAnimation_;
    }
    appliedModel_ = model;
  }

  void AnimatorComponent::PlayAnimation(const std::string& name, float transitionSeconds)
  {
    // Animation Files の名前を使えるように先に渡す。ここで済ませておけば、後の Awake や Draw が最初のアニメーションに戻さない
    ApplySkeletalAnimation();
    Model* model = FindModel(*GetOwner());
    if (!model) {
      return;
    }
    if (transitionSeconds > 0.0f) {
      model->SetAnimation(name, transitionSeconds);
    } else {
      model->SetAnimation(name);
    }
  }

  void AnimatorComponent::PlayClip(const std::string& clip, const AnimationPlayer::PlayOptions& options)
  {
    if (Object3d* target = FindTarget(*GetOwner())) {
      target->GetAnimator().Play(clip, "", options);
    }
  }

  void AnimatorComponent::StopClip(const std::string& clip)
  {
    if (Object3d* target = FindTarget(*GetOwner())) {
      target->GetAnimator().Stop(clip);
    }
  }

  void AnimatorComponent::StopAllClips()
  {
    if (Object3d* target = FindTarget(*GetOwner())) {
      target->GetAnimator().StopAll();
    }
  }

  void AnimatorComponent::SetAnimationLoop(const std::string& name, bool loop)
  {
    // モデルは無い名前の設定を捨てるので、Animation Files の名前にも効くように先に渡す
    ApplySkeletalAnimation();
    if (Model* model = FindModel(*GetOwner())) {
      model->SetAnimationLoop(name, loop);
    }
  }

  void AnimatorComponent::SetAnimationSpeed(float speed)
  {
    if (Model* model = FindModel(*GetOwner())) {
      model->SetAnimationSpeed(speed);
    }
  }

  void AnimatorComponent::SetAnimationPaused(bool paused)
  {
    if (Model* model = FindModel(*GetOwner())) {
      paused ? model->PauseAnimation() : model->ResumeAnimation();
    }
  }

  void AnimatorComponent::SetAnimationTime(float seconds)
  {
    if (Model* model = FindModel(*GetOwner())) {
      model->SetAnimationTime(seconds);
    }
  }

  const std::string& AnimatorComponent::GetCurrentAnimation() const
  {
    static const std::string kNone;
    const Model*             model = FindModel(*GetOwner());
    return model ? model->GetCurrentAnimationName() : kNone;
  }

  std::vector<std::string> AnimatorComponent::GetAnimationNames() const
  {
    const Model* model = FindModel(*GetOwner());
    return model ? model->GetAnimationNames() : std::vector<std::string>();
  }

  bool AnimatorComponent::IsAnimationFinished() const
  {
    const Model* model = FindModel(*GetOwner());
    return model && model->IsAnimationFinished(model->GetCurrentAnimationName());
  }

  bool AnimatorComponent::IsAnimationLooping(const std::string& name) const
  {
    const Model* model = FindModel(*GetOwner());
    return model && model->IsAnimationLooping(name);
  }

  float AnimatorComponent::GetAnimationSpeed() const
  {
    const Model* model = FindModel(*GetOwner());
    return model ? model->GetAnimationSpeed() : 0.0f;
  }

  bool AnimatorComponent::IsAnimationPaused() const
  {
    const Model* model = FindModel(*GetOwner());
    return model && model->IsAnimationPaused();
  }

  float AnimatorComponent::GetAnimationTime() const
  {
    const Model* model = FindModel(*GetOwner());
    return model ? model->GetAnimationTime() : 0.0f;
  }

  float AnimatorComponent::GetAnimationDuration() const
  {
    const Model* model = FindModel(*GetOwner());
    return model ? model->GetAnimationDuration() : 0.0f;
  }

  bool AnimatorComponent::IsClipPlaying(const std::string& clip) const
  {
    Object3d* target = FindTarget(*GetOwner());
    return target && target->GetAnimator().IsPlaying(clip);
  }

#ifdef TAKO_EDITOR
  bool AnimatorComponent::DrawCustomImGui()
  {
    Model* model = FindModel(*GetOwner());
    if (!model || !model->HasAnimation()) {
      ImGui::TextDisabled("The model of the Mesh component has no skeletal animation");
      return false;
    }

    bool changed = false;
    if (UI::BeginCombo("Animation", skeletalAnimation_.empty() ? "(none)" : skeletalAnimation_.c_str(), ImGuiComboFlags_HeightLarge)) {
      if (ImGui::Selectable("(none)", skeletalAnimation_.empty()) && !skeletalAnimation_.empty()) {
        skeletalAnimation_.clear();
        changed = true;
      }
      for (const std::string& name : model->GetAnimationNames()) {
        if (ImGui::Selectable(name.c_str(), name == skeletalAnimation_) && name != skeletalAnimation_) {
          skeletalAnimation_ = name;
          changed            = true;
        }
      }
      ImGui::EndCombo();
    }
    ImGui::SetItemTooltip("Animations in the model file and in Animation Files. (none) leaves the model on the one it plays first");

    ImGui::SeparatorText("Preview (not saved)");
    // 上の Animation Clip の Speed と ID が重ならないようにする
    ImGui::PushID("Preview");
    // スクリプトが PlayAnimation で切り替えると、上の Animation の欄（最初のアニメーション）と違う物が流れる
    const std::string current = GetCurrentAnimation();
    UI::Label("Playing");
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(current.c_str());
    bool isPaused = IsAnimationPaused();
    if (UI::Checkbox("Pause", &isPaused)) {
      SetAnimationPaused(isPaused);
    }
    float time = GetAnimationTime();
    if (UI::SliderFloat("Time", &time, 0.0f, GetAnimationDuration(), "%.2f s")) {
      SetAnimationTime(time);
    }
    float speed = GetAnimationSpeed();
    if (UI::SliderFloat("Speed", &speed, 0.0f, 2.0f, "%.2f")) {
      SetAnimationSpeed(speed);
    }
    bool isLooping = IsAnimationLooping(current);
    if (UI::Checkbox("Loop", &isLooping)) {
      SetAnimationLoop(current, isLooping);
    }
    ImGui::PopID();
    return changed;
  }
#endif

} // namespace Tako
