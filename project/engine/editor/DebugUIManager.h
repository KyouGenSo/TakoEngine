#pragma once

#ifdef TAKO_EDITOR

#include <array>
#include <vector>
#include <list>
#include <map>
#include <string>
#include <functional>
#include <unordered_map>
#include <chrono>
#include <memory>
#include <span>
#include "ShortcutTable.h"
#include "EditorUI.h"
#include "EditTracker.h"
#include "PrimitiveEditor.h"
#include "ParticleEditor.h"
#include "MaterialEditor.h"
#include "SceneEditor.h"
#include "ShaderEditor.h"
#include "RenderPipelineWindow.h"
#include "DebugViewport.h"
#include "EngineSettingsWindow.h"
#include "AssetBrowser.h"
#include "UILayoutEditor.h"
#include "CameraAnimationEditor.h"
#include "AnimationEditor.h"
#include "BehaviorTreeEditor.h"
#include "SceneRecovery.h"
#include "ScriptCompiler.h"
#include "UpdateChecker.h"

namespace Tako {

  /// <summary>
  /// デバッグ UI の統合管理クラス。シーンヒエラルキー、インスペクター、コンソール、パフォーマンスモニターなどを提供
  /// </summary>
  class TAKO_API DebugUIManager {
  public: //構造体
    /// <summary>
    /// ログタイプ
    /// </summary>
    enum class LogType {
      Info,
      Warning,
      Error
    };

    /// <summary>
    /// デバッグ UI のウィンドウ種別
    /// </summary>
    enum class Window : int {
      GameViewport,
      DebugViewport,
      SceneHierarchy,
      Inspector,
      Console,
      Performance,
      Assets,
      EngineSettings,
      InputDebug,
      CollisionDebug,
      Network,
      PostEffect,
      ParticleEditor,
      PrimitiveEditor,
      UIEditor,
      CameraAnimationEditor,
      AnimationEditor,
      BehaviorTreeEditor,
      MaterialEditor,
      ShaderEditor,
      RenderPipeline,
      ImGuiDemo,
      ImGuiMetrics,
      About,
      Count
    };

    /// <summary>
    /// ログ構造体
    /// </summary>
    struct LogEntry {
      LogType type;
      std::string message;
      std::string timestamp;
      int count = 1;  ///< まとめた一覧で、同じ内容が出た回数
    };

  private: //構造体
  private:
    static std::unique_ptr<DebugUIManager> instance_;  ///< シングルトン
    struct Token {};  ///< 外部からの直接生成を防ぐ生成キー
    ~DebugUIManager();

    friend struct std::default_delete<DebugUIManager>;

  public:
    explicit DebugUIManager(Token);
    DebugUIManager(const DebugUIManager&) = delete;
    DebugUIManager& operator=(const DebugUIManager&) = delete;

  public: //メンバー関数
    /// <summary>
    /// インスタンス取得
    /// </summary>
    /// <returns>DebugUIManager のインスタンス</returns>
    static DebugUIManager* GetInstance();

    /// <summary>
    /// 初期化
    /// </summary>
    void Initialize();

    /// <summary>
    /// 終了処理
    /// </summary>
    void Finalize();

    /// <summary>
    /// 更新
    /// </summary>
    void Update();

    /// <summary>
    /// 描画
    /// </summary>
    void Draw();

    /// <summary>
    /// スクリプトのビルドを進め、ビルドし直した Game.dll があれば差し替える。フレームの最初（前のフレームの GPU 処理が終わった後）に呼ぶ
    /// </summary>
    void UpdateGameModule();

    /// <summary>
    /// どのウィンドウでも効く F キー。Draw の最初の処理と About の一覧が使う
    /// </summary>
    static std::span<const ShortcutBinding<DebugUIManager>> Shortcuts();

    /// <summary>
    /// プリミティブエディターのプレビューをオフスクリーン RT へ描画
    /// TakoFramework::Draw() のシーン描画後・ImGui 描画前に呼ぶ
    /// </summary>
    void DrawPrimitivePreviewPass() { primitiveEditor_.DrawPreviewPass(); }

    /// <summary>
    /// パーティクルエディターのプレビューをオフスクリーン RT へ描画
    /// TakoFramework::Draw() の GPUParticle::Draw() 後・ImGui 描画前に呼ぶ
    /// </summary>
    void DrawParticlePreviewPass() { particleEditor_.DrawPreviewPass(); }

    /// <summary>
    /// アニメーションエディタの 3D プレビューをオフスクリーン RT へ描画
    /// TakoFramework::Draw() のシーン描画後・ImGui 描画前に呼ぶ
    /// </summary>
    void DrawAnimationPreviewPass() { animationEditor_.DrawPreviewPass(); }

    /// <summary>
    /// マテリアルエディターのプレビューをオフスクリーン RT へ描画
    /// TakoFramework::Draw() のシーン描画後・ImGui 描画前に呼ぶ
    /// </summary>
    void DrawMaterialPreviewPass() { materialEditor_.DrawPreviewPass(); }

    /// <summary>
    /// デバッグビューポートへシーンをデバッグカメラ視点で描画
    /// TakoFramework::Draw() の本編描画後・LineRenderer::Reset() 前に呼ぶ（本編の線分を流用するため）
    /// </summary>
    void DrawDebugViewportPass() { debugViewport_.DrawPass(); }

    /// <summary>
    /// UI Editor がシーン外のレイアウトをプレビュー編集中なら、ゲーム画面の上に重ねて描く
    /// TakoFramework::Draw() の SceneManager::Draw() 直後に呼ぶ
    /// </summary>
    void DrawUILayoutPreviewPass() {
      uiLayoutEditor_.DrawPreview();
      animationEditor_.DrawLayoutPreview();
    }

    /// <summary>
    /// 保存済みの個人設定（テーマ・音量・起動時に開くウィンドウなど）を読み込み適用する。全システムの初期化後に起動時 1 回だけ呼ぶ
    /// </summary>
    void LoadEditorSettings() {
      engineSettings_.LoadEditorSettings();
      windowVisibility_ = startupWindows_;
      if (engineSettings_.IsUpdateCheckEnabled()) {
        updateChecker_.Start();
      }
    }

    /// <summary>
    /// コンソールにログを追加
    /// </summary>
    /// <param name="message">ログメッセージ</param>
    /// <param name="type">ログの種類</param>
    void AddLog(const std::string& message, LogType type = LogType::Info);

    /// <summary>
    /// ログをクリア
    /// </summary>
    void ClearLogs();

    //============================================================
    //Setter
    //============================================================
    void SetWindowVisible(Window window, bool visible) { WindowFlag(window) = visible; }
    void SetEndFlagPtr(bool* pEndFlag) { pEndFlag_ = pEndFlag; }

    //============================================================
    //Getter
    //============================================================
    const std::vector<LogEntry>& GetLogs() const { return consoleLogs_; }

    ScriptCompiler& GetScriptCompiler() { return scriptCompiler_; }

    bool IsWindowVisible(Window window) const { return windowVisibility_[static_cast<size_t>(window)]; }

    /// <summary>
    /// カーソルがゲーム描画領域上にあるか。
    /// GameViewport 表示中はゲーム画像上、非表示(フルスクリーン)中は
    /// いずれの ImGui ウィンドウにもカーソルが無い状態を指す。
    /// ゲーム入力を ImGui 操作と排他にするゲートとして使う。
    /// </summary>
    /// <returns>カーソルがゲーム描画領域上にある場合 true</returns>
    bool IsCursorOverGameView() const;

  private: //非公開関数
    /// <summary>
    /// ウィンドウ表示フラグへの参照（ImGui の p_open やエディターへ渡すアドレスとしても使う）
    /// </summary>
    /// <param name="window">ウィンドウ種別</param>
    /// <returns>表示フラグ</returns>
    bool& WindowFlag(Window window) { return windowVisibility_[static_cast<size_t>(window)]; }

    /// <summary>
    /// ウィンドウの表示状態を反転
    /// </summary>
    /// <param name="window">ウィンドウ種別</param>
    void ToggleWindow(Window window) { WindowFlag(window) = !WindowFlag(window); }

    void RequestSceneChange(const std::string& sceneName);

    /// <summary>
    /// ゲームの DLL の型の物（シーン・BT エディタの木・GameSettings）を消して DLL を差し替え、作り直す。Play 中なら Edit に戻る
    /// </summary>
    void ReloadGameModule();

    /// <summary>
    /// Assets のダブルクリックとアセットの欄の Open で、種類ごとに開くエディタを登録する
    /// </summary>
    void RegisterAssetOpeners();

    /// <summary>
    /// ゲーム更新とサウンドを一時停止/再開する
    /// </summary>
    void SetGamePaused(bool paused);

    /// <summary>
    /// 1 フレームだけ進める（再生中なら一時停止してから進める）
    /// </summary>
    void StepFrame();

    /// <summary>
    /// Play 中なら Stop（Play を始めたシーンを作り直し、Play 前の中身に戻す）、Edit 中なら Play
    /// </summary>
    void TogglePlay();

    /// <summary>
    /// メインメニューバーを描画
    /// </summary>
    void DrawMainMenuBar();

    /// <summary>
    /// メニューかキーで選ばれた Undo / Redo を行う。このフレームの操作を各エディタが履歴に積み終えた後（Draw の最後）に呼ぶ
    /// </summary>
    void ApplyHistoryRequest();

    /// <summary>
    /// メニューバー右端の一時停止表示と FPS / フレーム時間
    /// </summary>
    void DrawFrameStats();

    /// <summary>
    /// Game Viewport 上部の一時停止/再開/Step ボタン
    /// </summary>
    void DrawPlaybackToolbar();

    /// <summary>
    /// スクリプトのコンパイル中だけ、画面の右下に動くバーと今のファイル名・経過秒を重ねる
    /// </summary>
    void DrawCompileProgress();

    /// <summary>
    /// シーンヒエラルキーウィンドウを描画
    /// </summary>
    void DrawSceneHierarchy();

    /// <summary>
    /// インスペクターウィンドウを描画
    /// </summary>
    void DrawInspector();

    /// <summary>
    /// コンソールウィンドウを描画
    /// </summary>
    void DrawConsole();

    /// <summary>
    /// パフォーマンスウィンドウを描画
    /// </summary>
    void DrawPerformance();

    /// <summary>
    /// ゲームビューポートを描画
    /// </summary>
    void DrawGameViewport();

    /// <summary>
    /// 入力デバッグウィンドウを描画
    /// </summary>
    void DrawInputDebug();

    /// <summary>
    /// コリジョンデバッグウィンドウを描画
    /// </summary>
    void DrawCollisionDebug();

    /// <summary>
    /// 通信の開始と、つながっている相手・通信量・悪い回線の再現のウィンドウを描画
    /// </summary>
    void DrawNetwork();

    /// <summary>
    /// エンジン情報とショートカット一覧のウィンドウを描画
    /// </summary>
    void DrawAbout();

    /// <summary>
    /// 未保存の変更が無ければ true。あれば一覧を集めて確認モーダルを予約し false を返す（×・Alt+F4・Exit メニューで呼ぶ）
    /// </summary>
    bool ConfirmExit();

    /// <summary>
    /// 終了の確認モーダル。Discard and Exit で終了フラグを立てる
    /// </summary>
    void DrawExitConfirmation();

    /// <summary>
    /// 前回の起動が落ちて、未保存のシーンの中身が残っていれば、読み込むか捨てるかを聞く
    /// </summary>
    void DrawRecoveryPrompt();

    /// <summary>
    /// Console の一覧にだけ足す（VS の出力には出さない）
    /// </summary>
    void PushLog(const std::string& message, LogType type);

    /// <summary>
    /// 離れた同じログが 1 行にまとまるかを確かめる（生成時に 1 回。ログが 1 件も無い時点で呼ぶ）
    /// </summary>
    void RunLogSelfTest();

    /// <summary>
    /// 現在のタイムスタンプを生成
    /// </summary>
    /// <returns>タイムスタンプ文字列</returns>
    std::string GetCurrentTimestamp();

  private: //メンバー変数

    //コンソールログ
    std::vector<LogEntry> consoleLogs_;             ///< 出た順
    std::list<LogEntry>   collapsedLogs_;           ///< 種類と文字が同じ物を 1 件にまとめた一覧（最初に出た順）
    std::array<int, 3>    logCounts_{};             ///< Clear してから出た数（LogType で添字）
    int                   maxConsoleLogs_ = 1000;
    bool                  isCollapsed_    = false;  ///< 同じ内容のログを 1 行にまとめて表示する
    bool                  showInfo_       = true;
    bool                  showWarning_    = true;
    bool                  showError_      = true;
    bool                  autoScroll_     = true;
    ImGuiTextFilter       consoleFilter_;

    std::map<std::pair<LogType, std::string>, std::list<LogEntry>::iterator> collapsedIndex_;  ///< collapsedLogs_ を種類と文字で引く

    std::array<bool, static_cast<size_t>(Window::Count)> windowVisibility_{};  ///< ウィンドウ表示フラグ（Window で添字）
    std::array<bool, static_cast<size_t>(Window::Count)> startupWindows_{};    ///< 起動時に開くウィンドウ（EngineSettingsWindow が編集・保存する）

    bool        isGameViewportHovered_  = false;    ///< 直近フレームでゲーム画像上にカーソルがあったか（DrawGameViewport で更新）
    bool        isPreviewInputCaptured_ = false;    ///< エディタプレビュー/デバッグビューがホバー中/操作中か。true の間は次フレームのゲーム入力を遮断する
    const char* focusRequest_           = nullptr;  ///< Assets から開いた窓の名前。Draw の終わりに前に出す

    //パフォーマンス計測
    float fpsHistory_[100] = { 0 };
    int   fpsHistoryIndex_ = 0;

    bool* pEndFlag_ = nullptr;  ///< アプリケーション終了フラグへのポインタ

    UpdateChecker updateChecker_;  ///< エンジンの新しいリリースの確認

    //スクリプトのビルドと差し替え
    ScriptCompiler                        scriptCompiler_;
    std::chrono::steady_clock::time_point lastModuleCheck_;         ///< Game.dll の更新時刻を最後に見た時刻（外でビルドされた DLL は 1 秒おきに見る）
    int                                   outdatedChecks_ = 0;      ///< Game.dll が変わったのを続けて見た回数
    bool                                  wasCompiling_   = false;  ///< 前のフレームにビルド中だった

    std::vector<SceneRecovery::Entry> pendingRecoveries_;  ///< 前回の起動が残した、未保存のシーンの中身（聞き終えた物から消す）

    //終了の確認
    std::vector<std::string> unsavedChanges_;                ///< 確認モーダルに出す未保存の一覧（ConfirmExit で集める）
    bool                     isExitPopupRequested_ = false;

    //全エディタで 1 本の Undo / Redo（履歴を持つツールより前に宣言し、後で破棄する）
    UndoJournal    undoJournal_;
    HistoryCommand historyRequest_ = HistoryCommand::None;  ///< メニューで選んだ操作。Draw の最後に行う

    //ツール
    PrimitiveEditor       primitiveEditor_;
    ParticleEditor        particleEditor_;
    DebugViewport         debugViewport_;
    EngineSettingsWindow  engineSettings_;
    AssetBrowser          assetBrowser_;
    UILayoutEditor        uiLayoutEditor_;
    CameraAnimationEditor cameraAnimationEditor_;
    AnimationEditor       animationEditor_;
    BehaviorTreeEditor    behaviorTreeEditor_;
    MaterialEditor        materialEditor_;
    SceneEditor           sceneEditor_;
    ShaderEditor          shaderEditor_;
    RenderPipelineWindow  renderPipelineWindow_;
  };

  /// <summary>
  /// DebugUIManager のコンソールにログを出す
  /// </summary>
  inline void LogToConsole(const std::string& message, DebugUIManager::LogType type = DebugUIManager::LogType::Info) {
    DebugUIManager::GetInstance()->AddLog(message, type);
  }

} // namespace Tako

#endif // TAKO_EDITOR