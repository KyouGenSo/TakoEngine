#pragma once
#include "BinaryPropertyVisitor.h"
#include "ByteStream.h"
#include "Component.h"
#include "PhysicsWorld.h"

#include <cstdint>
#include <deque>
#include <functional>
#include <span>
#include <utility>
#include <vector>

namespace Tako {

  /// <summary>
  /// プレイヤーが操作するキャラクターを、サーバーの返事を待たずに動かす。Character Controller・Network Object・Network Transform（Authority は Server）と同じ Actor に付ける。
  /// 持ち主の PC は、入力をサーバーへ送りながら、同じ入力ですぐに動く。サーバーは届いた入力で動かし、結果を返す。
  /// 結果がずれていたら、サーバーの位置まで戻し、その後の入力をやり直す。オフラインとホストでは、入力でそのまま動く
  /// </summary>
  TCLASS(DisplayName = "Network Character", Category = "Network", Requires = "NetworkTransformComponent")
  class TAKO_API NetworkCharacterComponent final : public Component {
    GENERATED_BODY()

  public: //メンバー関数
    /// <summary>
    /// 動かし方を決める。スクリプトの BeginPlay で、全部の PC で呼ぶ
    /// </summary>
    /// <param name="readInput">キーやスティックから、入力（TSTRUCT）を作る。持ち主の PC で、物理の 1 ステップごとに呼ばれる。
    /// 1 フレームに 0 回のことも 2 回のこともあるので、「押した瞬間」（TriggerKey など）ではなく「押している間」の値を入れる</param>
    /// <param name="move">入力から、Character Controller の速度と Actor の向きを決める（位置は変えない）。やり直しで同じステップが何度も呼ばれるので、
    /// 結果は input と Character Controller と state だけで決め、音やエフェクトは IsReplaying() が false のときだけ出す</param>
    template<class Input>
    void SetMovement(std::function<Input()> readInput, std::function<void(const Input& input, float fixedDeltaTime)> move)
    {
      readInput_ = [readInput = std::move(readInput)](ByteWriter& out) {
        Input              input = readInput();
        BinaryWriteVisitor visitor(out);
        input.Reflect(visitor);
      };
      move_ = [move = std::move(move)](ByteReader& in, float fixedDeltaTime) {
        Input             input{};
        BinaryReadVisitor visitor(in);
        input.Reflect(visitor);
        if (!in.IsValid()) { return false; }
        move(input, fixedDeltaTime);
        return true;
      };
    }

    /// <summary>
    /// 動かし方を決める。ジャンプの残り回数・ダッシュの残り時間のように、次のステップの動きを変える値があるときに使う
    /// </summary>
    /// <param name="state">その値（TSTRUCT。スクリプトのメンバー）。やり直しのときに、サーバーの値へ戻される</param>
    template<class Input, class State>
    void SetMovement(State& state, std::function<Input()> readInput, std::function<void(const Input& input, float fixedDeltaTime)> move)
    {
      SetMovement<Input>(std::move(readInput), std::move(move));
      writeState_ = [&state](ByteWriter& out) {
        BinaryWriteVisitor visitor(out);
        state.Reflect(visitor);
      };
      readState_ = [&state](ByteReader& in) {
        BinaryReadVisitor visitor(in);
        state.Reflect(visitor);
      };
    }

    void FixedTick(float fixedDeltaTime) override;

    /// <summary>
    /// 動かし方を決めたスクリプトが外されたら、もう呼ばない
    /// </summary>
    void OnSiblingRemoved(Component* removed) override;

    //=====================================
    //NetworkManager が呼ぶ
    //=====================================
    /// <summary>
    /// 持ち主の PC：サーバーがまだ受け取っていない入力を書く
    /// </summary>
    /// <returns>新しい入力が無ければ false</returns>
    bool WriteInputs(ByteWriter& out);

    /// <summary>
    /// サーバー：届いた入力を、次の FixedTick で動かす列に足す
    /// </summary>
    void ReadInputs(ByteReader& in);

    /// <summary>
    /// サーバー：最後に動かした入力の番号と、その結果を書く
    /// </summary>
    /// <returns>前に書いてから動かしていなければ false</returns>
    bool WriteResult(ByteWriter& out);

    /// <summary>
    /// 持ち主の PC：サーバーの結果と比べ、ずれていたらやり直す
    /// </summary>
    void ReadResult(ByteReader& in);

    /// <summary>
    /// 持ち主が変わったので、溜めた入力を捨てる
    /// </summary>
    void Reset();

    //=====================================
    //Getter
    //=====================================
    /// <summary>
    /// 過去の入力をやり直している最中なら true
    /// </summary>
    bool IsReplaying() const { return isReplaying_; }

    /// <summary>
    /// Character Controller を、物理のステップではなく、ここから動かすなら true
    /// </summary>
    bool IsSteppedByInput() const;

    /// <summary>
    /// この PC が先に動かしているなら true（サーバーから届いた位置は使わない）
    /// </summary>
    bool IsPredicted() const;

    /// <summary>
    /// これまでに、サーバーの結果とずれてやり直した回数
    /// </summary>
    uint32_t GetCorrectionCount() const { return correctionCount_; }

  private: //構造体
    struct ReceivedInput {
      uint32_t             tick;
      std::vector<uint8_t> bytes;
    };

    /// <summary>
    /// 先に動かした 1 ステップ
    /// </summary>
    struct PredictedStep {
      uint32_t                     tick;
      std::vector<uint8_t>         input;
      PhysicsWorld::CharacterState character;  ///< 動かした後
      std::vector<uint8_t>         state;      ///< 動かした後
    };

  private: //非公開関数
    /// <summary>
    /// 入力 1 つで、1 ステップ動かす
    /// </summary>
    void Step(std::span<const uint8_t> input);

    std::vector<uint8_t> SaveState() const;

    PhysicsWorld::CharacterHandle FindCharacter() const;

    /// <summary>
    /// 通信中で、サーバーが位置を決める設定なら true
    /// </summary>
    bool IsServerAuthoritative() const;

  private: //メンバー変数
    std::function<void(ByteWriter& out)>                      readInput_;
    std::function<bool(ByteReader& in, float fixedDeltaTime)> move_;
    std::function<void(ByteWriter& out)>                      writeState_;
    std::function<void(ByteReader& in)>                       readState_;
    bool                                                      isReplaying_ = false;

    //持ち主の PC
    std::deque<PredictedStep> history_;                  ///< サーバーの結果がまだ来ていないステップ（古い順）
    uint32_t                  tick_            = 0;      ///< 最後に動かしたステップの番号
    uint32_t                  sentTick_        = 0;
    uint32_t                  correctionCount_ = 0;

    //サーバー
    std::deque<ReceivedInput> receivedInputs_;           ///< まだ動かしていない入力（古い順）
    uint32_t                  receivedTick_    = 0;      ///< 最後に受け取った入力の番号
    uint32_t                  processedTick_   = 0;      ///< 最後に動かした入力の番号
    uint32_t                  reportedTick_    = 0;
    uint32_t                  credits_         = 0;      ///< 動かしてよい残りのステップ数。時間が経った分だけ増える
  };

} // namespace Tako
