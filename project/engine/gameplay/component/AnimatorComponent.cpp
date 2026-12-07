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
    Object3d* target = FindTarget(*GetOwner());
    if (target && playOnStart_ && !clip_.empty()) {
      target->GetAnimator().Play(clip_, "", { .speed = speed_ });
    }
  }

  void AnimatorComponent::EndPlay()
  {
    if (Object3d* target = FindTarget(*GetOwner())) {
      target->GetAnimator().StopAll();
    }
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
    bool isPaused = model->IsAnimationPaused();
    if (UI::Checkbox("Pause", &isPaused)) {
      isPaused ? model->PauseAnimation() : model->ResumeAnimation();
    }
    float time = model->GetAnimationTime();
    if (UI::SliderFloat("Time", &time, 0.0f, model->GetAnimationDuration(), "%.2f s")) {
      model->SetAnimationTime(time);
    }
    float speed = model->GetAnimationSpeed();
    if (UI::SliderFloat("Speed", &speed, 0.0f, 2.0f, "%.2f")) {
      model->SetAnimationSpeed(speed);
    }
    const std::string current   = model->GetCurrentAnimationName();
    bool              isLooping = model->IsAnimationLooping(current);
    if (UI::Checkbox("Loop", &isLooping)) {
      model->SetAnimationLoop(current, isLooping);
    }
    ImGui::PopID();
    return changed;
  }
#endif

} // namespace Tako
