#include "PixelArtComponent.h"
#include "RenderPipeline.h"

namespace Tako {

  void PixelArtComponent::Draw()
  {
    RenderPipeline::GetInstance()->RequestPixelArt({
      .dotResolution     = static_cast<uint32_t>(dotResolution_),
      .colorBands        = static_cast<uint32_t>(colorBands_),
      .outlineStrength   = outlineStrength_,
      .highlightStrength = highlightStrength_,
      .gridStep          = gridStep_,
    });
  }

} // namespace Tako
