#pragma once
#include "Component.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace Tako {

  /// <summary>
  /// 音を鳴らす（Unity の AudioSource、UE の AudioComponent。3D の定位は無い）。Play が始まったら鳴らし、終わったら止める
  /// </summary>
  TCLASS(DisplayName = "Audio Source")
  class TAKO_API AudioSourceComponent : public Component {
    GENERATED_BODY()

  public: //メンバー関数
    void BeginPlay() override;

    void EndPlay() override;

    /// <summary>
    /// オフで止め、オンで（Play On Start なら）最初から鳴らす
    /// </summary>
    void OnActiveChanged(bool active) override;

    /// <summary>
    /// 鳴っている音の音量を変える
    /// </summary>
    void PostEditChange() override;

    /// <summary>
    /// 最初から鳴らす（鳴っていれば止めてから。PlayOneShot で重ねた音は止めない）。スクリプトから呼ぶ
    /// </summary>
    void Play();

    /// <summary>
    /// Sound の欄の音を、鳴っている音を止めずに重ねて鳴らす（Unity の PlayOneShot に当たるが、鳴らす音と音量の倍率は渡せない）。ループはしない
    /// </summary>
    void PlayOneShot();

    /// <summary>
    /// Play と PlayOneShot で鳴らした音を全部止める
    /// </summary>
    void Stop();

  private: //非公開関数
    /// <summary>
    /// Sound の欄の音を、新しいボイスで鳴らす。欄が空か、読めなければ nullopt
    /// </summary>
    std::optional<uint32_t> StartVoice(bool loop) const;

  private: //メンバー変数
    TPROPERTY(Edit, Asset = "Sound")
    std::string sound_;
    TPROPERTY(Edit, ClampMin = 0, ClampMax = 1, Speed = 0.01)
    float       volume_      = 1.0f;
    TPROPERTY(Edit)
    bool        loop_        = false;
    TPROPERTY(Edit)
    bool        playOnStart_ = true;

    std::optional<uint32_t> voice_;          ///< Play で鳴らしている音（0 も有効なハンドル）
    std::vector<uint32_t>   oneShotVoices_;  ///< PlayOneShot で鳴らした音。鳴り終わった物は、次の PlayOneShot で外す
  };

} // namespace Tako
