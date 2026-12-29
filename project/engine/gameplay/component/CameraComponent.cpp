#include "CameraComponent.h"
#include "Actor.h"

namespace Tako {

  void CameraComponent::ApplyTo(Camera& camera) const
  {
    const Transform transform = GetOwner()->GetWorldTransform();
    camera.SetRotate(transform.rotate);
    camera.SetTranslate(transform.translate);
    camera.SetFovY(fovY_);
    camera.SetNearClip(nearClip_);
    camera.SetFarClip(farClip_);
    camera.Update();
  }

} // namespace Tako
