#pragma once
#include "Component.h"
#include "ColorFunc.h"

namespace Tako {

  /// <summary>
  /// シーンの不透明の描画物を、カメラを動かしてもちらつかないドットで描く。オフにすると、ふつうの描画に戻る
  /// </summary>
  TCLASS(DisplayName = "Pixel Art")
  class TAKO_API PixelArtComponent : public Component {
    GENERATED_BODY()

  public: //メンバー関数
    void Draw() override;

  private: //メンバー変数
    TPROPERTY(Edit, Tooltip = "ドットの細かさ。小さいほどドットが大きくなる", ClampMin = 128, ClampMax = 512)
    int32_t dotResolution_     = 384;
    TPROPERTY(Edit, Tooltip = "明るさの段数。小さいほど、はっきり塗り分ける", ClampMin = 2, ClampMax = 256)
    int32_t colorBands_        = 32;
    TPROPERTY(Edit, Tooltip = "物の輪郭と、角の奥側を暗くする段数", ClampMin = 0, Speed = 0.05)
    float   outlineStrength_   = 1.0f;
    TPROPERTY(Edit, Tooltip = "輪郭の太さ（ドットの数）。0 で輪郭なし", ClampMin = 0, ClampMax = 8)
    int32_t outlineWidth_      = 1;
    TPROPERTY(Edit, Tooltip = "輪郭に混ぜる色。A が混ぜる割合で、0 なら元の色を暗くするだけ、1 ならこの色で塗る")
    Color   outlineColor_      = { 0.0f, 0.0f, 0.0f, 0.0f };
    TPROPERTY(Edit, Tooltip = "手前を向いた角を明るくする段数。0 で無し", ClampMin = 0, Speed = 0.05)
    float   highlightStrength_ = 1.0f;
    TPROPERTY(Edit, Tooltip = "ドットの元になる視点を置く間隔。大きいほどドットの切り替わりが減り、物の陰にちらつく所が増える", ClampMin = 0.1, Speed = 0.05)
    float   gridStep_          = 1.0f;
  };

} // namespace Tako
