#include "PixelArtComponent.h"
#include "RenderPipeline.h"

namespace Tako {

  void PixelArtComponent::Draw()
  {
    RenderPipeline::GetInstance()->RequestPixelArt({
      .dotResolution     = static_cast<uint32_t>(dotResolution_),
      .colorBands        = static_cast<uint32_t>(colorBands_),
      .outlineStrength   = outlineStrength_,
      .outlineWidth      = static_cast<uint32_t>(outlineWidth_),
      .outlineColor      = outlineColor_,
      .highlightStrength = highlightStrength_,
      .gridStep          = gridStep_,
    });
  }

} // namespace Tako
