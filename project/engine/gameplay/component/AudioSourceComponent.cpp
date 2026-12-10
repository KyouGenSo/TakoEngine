#include "AudioSourceComponent.h"
#include "Actor.h"
#include "Audio.h"

namespace Tako {

  void AudioSourceComponent::BeginPlay()
  {
    if (playOnStart_ && GetOwner()->IsActiveInHierarchy()) {
      Play();
    }
  }

  void AudioSourceComponent::OnActiveChanged(bool active)
  {
    if (!active) {
      Stop();
    } else if (playOnStart_ && GetOwner()->HasBegunPlay()) {
      Play();
    }
  }

  void AudioSourceComponent::EndPlay()
  {
    Stop();
  }

  void AudioSourceComponent::PostEditChange()
  {
    Audio* audio = Audio::GetInstance();
    if (voice_ && audio->IsPlaying(*voice_)) {
      audio->SetVolume(*voice_, volume_);
    }
    for (const uint32_t voice : oneShotVoices_) {
      if (audio->IsPlaying(voice)) {
        audio->SetVolume(voice, volume_);
      }
    }
  }

  void AudioSourceComponent::Play()
  {
    if (voice_) {
      Audio::GetInstance()->StopWave(*voice_);
    }
    voice_ = StartVoice(loop_);
  }

  void AudioSourceComponent::PlayOneShot()
  {
    std::erase_if(oneShotVoices_, [](uint32_t voice) { return !Audio::GetInstance()->IsPlaying(voice); });
    if (const std::optional<uint32_t> voice = StartVoice(false)) {
      oneShotVoices_.push_back(*voice);
    }
  }

  void AudioSourceComponent::Stop()
  {
    Audio* audio = Audio::GetInstance();
    if (voice_) {
      audio->StopWave(*voice_);
      voice_.reset();
    }
    for (const uint32_t voice : oneShotVoices_) {
      audio->StopWave(voice);
    }
    oneShotVoices_.clear();
  }

  std::optional<uint32_t> AudioSourceComponent::StartVoice(bool loop) const
  {
    if (sound_.empty()) {
      return std::nullopt;
    }
    Audio*                        audio = Audio::GetInstance();
    const std::optional<uint32_t> data  = sound_.ends_with(".mp3") ? audio->LoadMP3File(sound_) : audio->LoadWaveFile(sound_);
    if (!data) {
      return std::nullopt;
    }
    return audio->Play(*data, loop, volume_);
  }

} // namespace Tako
