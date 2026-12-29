#include "DebugUIManager.h"
#include "FrameTimer.h"
#include "SrvManager.h"
#include "RtvManager.h"
#include "DsvManager.h"
#include "TextureManager.h"
#include "Renderer.h"
#include "Input.h"
#include "NetworkManager.h"
#include "PhysicsWorld.h"
#include "PostEffectManager.h"
#include "RenderPipeline.h"
#include "WinApp.h"
#include "DX12Basic.h"
#include "ModelManager.h"
#include "ShadowRenderer.h"
#include "SceneManager.h"
#include "BaseScene.h"
#include "imgui_internal.h"
#include "LineRenderer.h"
#include "GPUParticle.h"
#include "Logger.h"
#include "StringUtility.h"
#include "EmitterManager.h"
#include "Audio.h"
#include "BehaviorTreeEditor.h"
#include "GameModule.h"
#include "NewScript.h"
#include "Project.h"
#include "ProjectBrowser.h"
#include "UnsavedChangesModal.h"

#include <algorithm>
#include <cassert>
#include <cctype>
#include <iomanip>
#include <sstream>
#include <set>
#include <map>
#include <unordered_map>
#include <cstring>
#include <chrono>
#include <format>
#include <span>
#include <cmath>
#include <utility>

namespace Tako {

  namespace {
    using Window = DebugUIManager::Window;

    // F12 / F10 で一括切り替えするメインウィンドウ
    constexpr Window kMainWindows[] = {
      Window::SceneHierarchy, Window::Inspector, Window::GameViewport, Window::Console, Window::Performance, Window::Assets
    };

    constexpr float kMenuBarGap        = 6.0f;   // メニューバーの区切り線の左右に足す余白(px)
    constexpr float kMenuBarRightInset = 12.0f;  // 右端の表示とウィンドウ端の間隔(px)

    using ShortcutSection = std::pair<const char*, void (*)()>;  // 項目名と、その表を描く関数

    // About に並べる順
    constexpr ShortcutSection kShortcutSections[] = {
      { "General",                                            [] { DrawShortcutTable(DebugUIManager::Shortcuts()); } },
      { "All Editors",                                        [] { DrawShortcutTable(HistoryShortcuts()); } },
      { "3D Preview (Debug Viewport / Particle / Primitive)", [] { DrawShortcutTable(ViewportCameraController::Shortcuts()); } },
      { "UI Editor",                                          [] { DrawShortcutTable(UILayoutEditor::Shortcuts()); } },
      { "Camera Animation Editor",                            [] { DrawShortcutTable(CameraAnimationEditor::Shortcuts()); } },
      { "Animation Editor",                                   [] { DrawShortcutTable(AnimationEditor::Shortcuts()); } },
      { "Particle Editor",                                    [] { DrawShortcutTable(ParticleEditor::Shortcuts()); } },
      { "Primitive Editor",                                   [] { DrawShortcutTable(PrimitiveEditor::Shortcuts()); } },
      { "Material Editor",                                    [] { DrawShortcutTable(MaterialEditor::Shortcuts()); } },
      { "Scene Hierarchy / Inspector (Actors)",               [] { DrawShortcutTable(SceneEditor::Shortcuts()); } },
      { "Shader Editor",                                      [] { DrawShortcutTable(ShaderEditor::Shortcuts()); } },
      { "Render Pipeline",                                    [] { DrawShortcutTable(RenderPipelineWindow::Shortcuts()); } },
      { "PostEffect Editor",                                  [] { DrawShortcutTable(PostEffectManager::Shortcuts()); } },
      { "Engine Settings",                                    [] { DrawShortcutTable(EngineSettingsWindow::Shortcuts()); } },
      { "Behavior Tree Editor",                               [] { DrawShortcutTable(BehaviorTreeEditor::Shortcuts()); } },
      { "Assets",                                             [] { DrawShortcutTable(AssetBrowser::Shortcuts()); } },
    };

    /// <summary>
    /// 「ファイル(行[,列]): …」で始まるログ（コンパイラのエラー）なら、そのファイルの行を VS で開く
    /// </summary>
    void OpenLogLocation(const std::string& message) {
      // ドライブ名の「:」の後ろから探す（C:\...(12,5): error ...）
      const size_t open  = message.find('(', 2);
      const size_t close = open == std::string::npos ? open : message.find_first_of(",)", open);
      if (close == std::string::npos || close == open + 1 || !std::all_of(message.begin() + open + 1, message.begin() + close, [](unsigned char c) { return std::isdigit(c); })) {
        return;
      }
      const std::filesystem::path path = StringUtility::ConvertString(message.substr(0, open));
      std::error_code             error;
      if (std::filesystem::is_regular_file(path, error)) {
        OpenSourceFile(path, std::stoi(message.substr(open + 1, close - open - 1)));
      }
    }

    /// <summary>
    /// メニューバー用の区切り線（メニューバー内の Separator は縦線になる）
    /// </summary>
    void MenuBarSeparator() {
      ImGui::Dummy(ImVec2(kMenuBarGap, 0.0f));
      // 既定の Separator 色はメニューバー背景とほぼ同色で見えないため、控えめな文字色を使う
      ImGui::PushStyleColor(ImGuiCol_Separator, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
      ImGui::Separator();
      ImGui::PopStyleColor();
      ImGui::Dummy(ImVec2(kMenuBarGap, 0.0f));
    }

    /// <summary>
    /// MenuBarSeparator が占める幅（右寄せの幅計算用）
    /// </summary>
    float MenuBarSeparatorWidth() {
      // Dummy・縦線(1px)・Dummy の 3 アイテム分の幅と、それぞれの後ろに入る ItemSpacing
      return kMenuBarGap * 2.0f + 1.0f + ImGui::GetStyle().ItemSpacing.x * 3.0f;
    }
  }

  // シングルトンインスタンス
  std::unique_ptr<DebugUIManager> DebugUIManager::instance_ = nullptr;

  DebugUIManager::DebugUIManager(Token) {
    RunLogSelfTest();
  }
  DebugUIManager::~DebugUIManager() = default;

  DebugUIManager* DebugUIManager::GetInstance() {
    if (!instance_) {
      instance_ = std::make_unique<DebugUIManager>(Token{});
    }
    return instance_.get();
  }

  void DebugUIManager::Initialize() {
    RunUndoJournalSelfTest();
#ifdef _DEBUG
    RunAssetFilterSelfTest();
#endif
    UndoJournal::Current() = &undoJournal_;

    // この起動が書き始める前に読む（残っていれば、前回は正常に終了していない）
    pendingRecoveries_ = SceneRecovery::ReadAll();

    // 個人設定に起動時ウィンドウが保存されていない場合の既定（LoadEditorSettings で表示状態へ適用される）
    for (Window window : { Window::GameViewport, Window::SceneHierarchy, Window::Inspector, Window::Console, Window::Assets }) {
      startupWindows_[static_cast<size_t>(window)] = true;
    }

    const ViewportCameraSettings* cameraSettings = &engineSettings_.GetViewportCameraSettings();
    primitiveEditor_.Initialize(&WindowFlag(Window::PrimitiveEditor), cameraSettings);
    particleEditor_.Initialize(&WindowFlag(Window::ParticleEditor), &engineSettings_.GetParticleEditorGrid(), cameraSettings);
    materialEditor_.Initialize(&WindowFlag(Window::MaterialEditor), cameraSettings);
    shaderEditor_.Initialize(&WindowFlag(Window::ShaderEditor));
    renderPipelineWindow_.Initialize(&WindowFlag(Window::RenderPipeline));
    debugViewport_.Initialize(&WindowFlag(Window::DebugViewport), &engineSettings_.GetDebugViewportGrid(), cameraSettings, &sceneEditor_);
    engineSettings_.Initialize(&WindowFlag(Window::EngineSettings), startupWindows_);
    assetBrowser_.Initialize(&WindowFlag(Window::Assets));
    uiLayoutEditor_.Initialize(&WindowFlag(Window::UIEditor));
    cameraAnimationEditor_.Initialize(&WindowFlag(Window::CameraAnimationEditor), &debugViewport_);
    animationEditor_.Initialize(&WindowFlag(Window::AnimationEditor), cameraSettings);
    behaviorTreeEditor_.Initialize({});
    RegisterAssetOpeners();

    // ×ボタン・Alt+F4 で未保存の変更があれば閉じずに確認する
    WinApp::GetInstance()->SetCloseHandler([this] { return ConfirmExit(); });

    // Logger::Log（VS の出力だけだった物）も Console に出す。末尾の改行は落とす
    Logger::SetSink([](const std::string& message) {
      const size_t end = message.find_last_not_of("\r\n");
      if (end != std::string::npos) {
        GetInstance()->PushLog(message.substr(0, end + 1), LogType::Info);
      }
    });

    // 初期ログ
    AddLog("DebugUIManager Initialized", LogType::Info);
    AddLog("TakoEngine Ready", LogType::Info);
  }

  void DebugUIManager::RegisterAssetOpeners() {
    // 開く先の窓を表示して前に出す（ドッキングで別のタブの裏にあることがある）
    auto opener = [this](Window window, const char* title, std::function<void(const std::string&)> open) {
      return [this, window, title, open = std::move(open)](const std::string& value) {
        WindowFlag(window) = true;
        focusRequest_      = title;
        open(value);
      };
    };
    SetAssetOpener("Material", opener(Window::MaterialEditor, WindowTitle::kMaterialEditor, [this](const std::string& name) { materialEditor_.RequestOpen(name); }));
    SetAssetOpener("AnimationClip", opener(Window::AnimationEditor, WindowTitle::kAnimationEditor, [this](const std::string& name) { animationEditor_.RequestOpen(name); }));
    SetAssetOpener("CameraAnimation", opener(Window::CameraAnimationEditor, WindowTitle::kCameraAnimationEditor, [this](const std::string& name) { cameraAnimationEditor_.RequestOpen(name); }));
    SetAssetOpener("UILayout", opener(Window::UIEditor, WindowTitle::kUIEditor, [this](const std::string& name) { uiLayoutEditor_.OpenLayout(name); }));
    SetAssetOpener("ParticlePreset", opener(Window::ParticleEditor, WindowTitle::kParticleEditor, [this](const std::string& name) { particleEditor_.OpenPreset(name); }));
    SetAssetOpener("PostEffectProfile", opener(Window::PostEffect, WindowTitle::kPostEffectEditor,[](const std::string& name) { PostEffectManager::GetInstance()->LoadProfile(name); }));
    SetAssetOpener("Prefab", opener(Window::SceneHierarchy, WindowTitle::kSceneHierarchy, [this](const std::string& name) { sceneEditor_.RequestSpawn(name); }));
    SetAssetOpener("Scene", [this](const std::string& name) { RequestSceneChange(name); });
    // 未保存の変更があれば、エディタが確認を出してから切り替える
    SetAssetOpener("BehaviorTree", opener(Window::BehaviorTreeEditor, WindowTitle::kBehaviorTreeEditor, [this](const std::string& name) { behaviorTreeEditor_.SwitchTree(name); }));
  }

  void DebugUIManager::Finalize() {
    // この後に消える履歴（ゲームが持つエディタなど）が、破棄した順番に触らないようにする
    UndoJournal::Current() = nullptr;
    // 未保存の変更は、終了の確認で捨てると決まっている
    sceneEditor_.DiscardRecovery();
    WinApp::GetInstance()->SetCloseHandler(nullptr);
    Logger::SetSink(nullptr);
    ClearLogs();
    primitiveEditor_.Finalize();
    materialEditor_.Finalize();
    particleEditor_.Finalize();
    debugViewport_.Finalize();
    animationEditor_.Finalize();
    behaviorTreeEditor_.Finalize();
    instance_.reset();
  }

  std::span<const ShortcutBinding<DebugUIManager>> DebugUIManager::Shortcuts() {
    static constexpr ShortcutBinding<DebugUIManager> kShortcuts[] = {
      { ImGuiKey_F1,  ImGuiInputFlags_None, "Debug Viewport",      [](DebugUIManager& manager) { manager.ToggleWindow(Window::DebugViewport); } },
      { ImGuiKey_F2,  ImGuiInputFlags_None, "Scene Hierarchy",     [](DebugUIManager& manager) { manager.ToggleWindow(Window::SceneHierarchy); } },
      { ImGuiKey_F3,  ImGuiInputFlags_None, "Inspector",           [](DebugUIManager& manager) { manager.ToggleWindow(Window::Inspector); } },
      { ImGuiKey_F4,  ImGuiInputFlags_None, "Game Viewport",       [](DebugUIManager& manager) { manager.ToggleWindow(Window::GameViewport); } },
      { ImGuiKey_F5,  ImGuiInputFlags_None, "Console",             [](DebugUIManager& manager) { manager.ToggleWindow(Window::Console); } },
      { ImGuiKey_F6,  ImGuiInputFlags_None, "Performance",         [](DebugUIManager& manager) { manager.ToggleWindow(Window::Performance); } },
      { ImGuiKey_F7,  ImGuiInputFlags_None, "Pause / Resume",      [](DebugUIManager& manager) { manager.SetGamePaused(!FrameTimer::GetInstance()->IsPaused()); } },
      { ImGuiKey_F8,  ImGuiInputFlags_None, "Step Frame",          [](DebugUIManager& manager) { manager.StepFrame(); } },
      { ImGuiKey_F9,  ImGuiInputFlags_None, "Play / Stop (Edit)",  [](DebugUIManager& manager) { manager.TogglePlay(); } },
      { ImGuiMod_Ctrl | ImGuiKey_B, ImGuiInputFlags_None, "Compile Scripts", [](DebugUIManager& manager) { manager.scriptCompiler_.Compile(); } },
      { ImGuiKey_F10, ImGuiInputFlags_None, "Show Main Windows",   [](DebugUIManager& manager) {
        for (Window window : kMainWindows) {
          manager.WindowFlag(window) = true;
        }
      } },
      // 処理は TakoFramework::Update（Release でも効くよう、この表ではなく Input で読む）
      { ImGuiKey_F11, ImGuiInputFlags_None, "Fullscreen" },
      { ImGuiKey_F12, ImGuiInputFlags_None, "Toggle Main Windows", [](DebugUIManager& manager) {
        for (Window window : kMainWindows) {
          manager.ToggleWindow(window);
        }
      } },
    };
    return kShortcuts;
  }

  void DebugUIManager::UpdateGameModule() {
    updateChecker_.Update();

    const bool wasCompiling = scriptCompiler_.IsCompiling();
    scriptCompiler_.Update();
    // ビルドが始まったら（ボタン・キー・自動のどれでも）、差し替わった後のコードで落ちても未保存の変更が残るようにする
    if (scriptCompiler_.IsCompiling() && !wasCompiling_) {
      sceneEditor_.SaveRecovery();
    }
    wasCompiling_ = scriptCompiler_.IsCompiling();
    if (wasCompiling_) {
      return;
    }
    // 自分のビルドが終わったフレームはすぐ見る。それ以外（VS など外でのビルド）は 1 秒おきに見る
    const auto now = std::chrono::steady_clock::now();
    if (!wasCompiling && now - lastModuleCheck_ < std::chrono::seconds(1)) {
      return;
    }
    lastModuleCheck_ = now;
    if (!GameModule::IsOutdated()) {
      outdatedChecks_ = 0;
      return;
    }
    // 外でのビルドは、DLL の後に PDB を書き終えるまで待つ（2 回続けて見えてから差し替える）
    if (!wasCompiling && ++outdatedChecks_ < 2) {
      return;
    }
    outdatedChecks_ = 0;
    ReloadGameModule();
  }

  void DebugUIManager::ReloadGameModule() {
    SceneManager* sceneManager = SceneManager::GetInstance();
    if (!sceneManager->CanReloadModule()) {
      return;
    }
    sceneEditor_.SaveRecovery();
    const bool  wasPlaying = sceneManager->IsPlaying();
    std::string tree;
    const bool  isReloaded = GameModule::Reload([&] {
      tree = behaviorTreeEditor_.ReleaseForModuleReload();
      engineSettings_.ReleaseForModuleReload();
      sceneManager->UnloadSceneForModuleReload();
    });
    if (!isReloaded) {
      return;
    }
    sceneManager->RestoreSceneAfterModuleReload();
    engineSettings_.RestoreAfterModuleReload();
    behaviorTreeEditor_.RestoreAfterModuleReload(tree);
    AddLog(wasPlaying ? "Scripts reloaded (Play was stopped)" : "Scripts reloaded");
  }

  void DebugUIManager::Update() {
    // 表示状態に関わらず毎フレーム呼ぶ（非表示検知でプレビューを解放するため）
    primitiveEditor_.Update();
    materialEditor_.Update();
    BaseScene* scene = SceneManager::GetInstance()->GetCurrentScene();
    particleEditor_.SetEmitterManager(scene ? &scene->GetEmitterManager() : nullptr);
    particleEditor_.SetForceFieldManager(scene ? &scene->GetForceFieldManager() : nullptr);
    particleEditor_.Update();
    debugViewport_.Update();
    uiLayoutEditor_.Update();
    cameraAnimationEditor_.Update();
    animationEditor_.Update();
    sceneEditor_.Update();
  }

  void DebugUIManager::Draw() {
#ifdef TAKO_EDITOR
    isPreviewInputCaptured_ = false;

    // どのウィンドウにフォーカスがあっても効かせる。文字の入力中は入力欄に任せる
    if (!ImGui::GetIO().WantTextInput) {
      ProcessShortcuts(Shortcuts(), *this, ShortcutScope::Global);
    }

    // メインメニューバー
    DrawMainMenuBar();

    // 各ウィンドウの描画
    if (WindowFlag(Window::SceneHierarchy)) DrawSceneHierarchy();
    if (WindowFlag(Window::Inspector)) DrawInspector();
    if (WindowFlag(Window::Console)) DrawConsole();
    if (WindowFlag(Window::Performance)) DrawPerformance();
    if (WindowFlag(Window::GameViewport)) {
      DrawGameViewport();
    } else {
      Input::GetInstance()->SetGameView({}, {});
    }
    assetBrowser_.Draw();
    isPreviewInputCaptured_ |= debugViewport_.Draw();
    engineSettings_.Draw();
    if (WindowFlag(Window::InputDebug)) DrawInputDebug();
    if (WindowFlag(Window::CollisionDebug)) DrawCollisionDebug();
    if (WindowFlag(Window::Network)) DrawNetwork();
    isPreviewInputCaptured_ |= particleEditor_.Draw();
    isPreviewInputCaptured_ |= primitiveEditor_.Draw();
    uiLayoutEditor_.Draw();
    cameraAnimationEditor_.Draw();
    isPreviewInputCaptured_ |= animationEditor_.Draw();
    // エディタは自分の表示フラグを持つので、描く前後で写す（× で閉じたのを拾う）
    behaviorTreeEditor_.SetVisible(WindowFlag(Window::BehaviorTreeEditor));
    behaviorTreeEditor_.Update();
    WindowFlag(Window::BehaviorTreeEditor) = behaviorTreeEditor_.IsVisible();
    isPreviewInputCaptured_ |= materialEditor_.Draw();
    shaderEditor_.Draw();
    renderPipelineWindow_.Draw();
    if (WindowFlag(Window::ImGuiDemo)) ImGui::ShowDemoWindow(&WindowFlag(Window::ImGuiDemo));
    if (WindowFlag(Window::ImGuiMetrics)) ImGui::ShowMetricsWindow(&WindowFlag(Window::ImGuiMetrics));
    if (WindowFlag(Window::About)) DrawAbout();

    // PostEffect は独自の描画を持つ
    if (WindowFlag(Window::PostEffect)) {
      PostEffectManager::GetInstance()->DrawImgui(&WindowFlag(Window::PostEffect));
    }

    DrawCompileProgress();
    DrawBakeFontProgress();
    DrawExitConfirmation();
    DrawRecoveryPrompt();
    DrawNewScriptPopup();
    DrawNewProjectPopup();
    ApplyHistoryRequest();

    // 窓を初めて開いたフレームはまだ作られていないので、見つかるまで次のフレームでも試す
    if (focusRequest_ && ImGui::FindWindowByName(focusRequest_)) {
      ImGui::SetWindowFocus(focusRequest_);
      focusRequest_ = nullptr;
    }

    // ImGui 構築はゲーム更新より後なので、判定結果は次フレームの Input::Update で反映される
    Input* input = Input::GetInstance();
    input->SetBlocked(isPreviewInputCaptured_);
    // エディタのパネル操作がゲームに届かないよう、画面外のクリックと入力欄への文字入力・UI Editor の矢印キー移動を止める
    input->SetMouseButtonsBlocked(!IsCursorOverGameView());
    input->SetKeyboardBlocked(ImGui::GetIO().WantTextInput || uiLayoutEditor_.WantsKeyboard());
    // ゲームが隠したまま Play を終えても、編集では出るようにする
    if (!SceneManager::GetInstance()->IsPlaying()) {
      input->SetCursorVisible(true);
    }
#endif
  }

  bool DebugUIManager::ConfirmExit() {
    unsavedChanges_.clear();
    uiLayoutEditor_.CollectUnsavedChanges(unsavedChanges_);
    cameraAnimationEditor_.CollectUnsavedChanges(unsavedChanges_);
    animationEditor_.CollectUnsavedChanges(unsavedChanges_);
    particleEditor_.CollectUnsavedChanges(unsavedChanges_);
    primitiveEditor_.CollectUnsavedChanges(unsavedChanges_);
    materialEditor_.CollectUnsavedChanges(unsavedChanges_);
    sceneEditor_.CollectUnsavedChanges(unsavedChanges_);
    shaderEditor_.CollectUnsavedChanges(unsavedChanges_);
    renderPipelineWindow_.CollectUnsavedChanges(unsavedChanges_);
    engineSettings_.CollectUnsavedChanges(unsavedChanges_);
    PostEffectManager::GetInstance()->CollectUnsavedChanges(unsavedChanges_);
    for (const BehaviorTreeEditor* editor : BehaviorTreeEditor::GetInstances()) {
      editor->CollectUnsavedChanges(unsavedChanges_);
    }

    if (unsavedChanges_.empty()) {
      return true;
    }
    isExitPopupRequested_ = true;
    return false;
  }

  void DebugUIManager::DrawExitConfirmation() {
    std::string message = "Unsaved changes will be lost:";
    for (const std::string& item : unsavedChanges_) {
      message += "\n  " + item;
    }
    if (DrawUnsavedChangesModal("Unsaved Changes##Exit", isExitPopupRequested_, message, "Exit") == UnsavedChoice::Proceed && pEndFlag_) {
      *pEndFlag_ = true;
    }
  }

  void DebugUIManager::DrawRecoveryPrompt() {
    constexpr const char* kPopupName = "Restore Unsaved Changes";
    // 1 つ読み込み終えてから、次を聞く
    if (pendingRecoveries_.empty() || sceneEditor_.IsRecovering()) {
      return;
    }
    if (!ImGui::IsPopupOpen(kPopupName)) {
      ImGui::OpenPopup(kPopupName);
    }
    if (!ImGui::BeginPopupModal(kPopupName, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
      return;
    }
    const SceneRecovery::Entry& entry = pendingRecoveries_.front();
    ImGui::Text("The editor did not exit normally last time.");
    ImGui::Text("Unsaved changes of the scene \"%s\" were kept.", entry.sceneName.c_str());
    ImGui::TextDisabled("If it crashed, a dump that Visual Studio can open is in Generated/Crashes");
    ImGui::Spacing();
    const bool isRestored  = ImGui::Button(ICON_FA_ROTATE_LEFT "  Restore");
    ImGui::SameLine();
    const bool isDiscarded = ImGui::Button("Discard");
    if (isRestored) {
      sceneEditor_.RequestRecovery(entry.sceneName, entry.content);
    }
    else if (isDiscarded) {
      SceneRecovery::Remove(entry.sceneName);
    }
    if (isRestored || isDiscarded) {
      pendingRecoveries_.erase(pendingRecoveries_.begin());
      ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
  }

  void DebugUIManager::ApplyHistoryRequest() {
    HistoryCommand command = std::exchange(historyRequest_, HistoryCommand::None);
    // 文字の入力中の Ctrl+Z は、入力欄の Undo に任せる
    if (command == HistoryCommand::None && !ImGui::GetIO().WantTextInput) {
      command = ReadHistoryShortcut();
    }
    // 操作の途中（EditGate::EndOperation と同じ判定）と、確認モーダルの間は戻さない
    if (command == HistoryCommand::None || ImGui::IsAnyItemActive() || ImGui::IsAnyMouseDown() || ImGui::GetTopMostPopupModal()) {
      return;
    }
    undoJournal_.Apply(command == HistoryCommand::Undo);
  }

  void DebugUIManager::DrawMainMenuBar() {
    MenuTarget& target = GetMenuTarget();
    // 前のフレームに相手が取り出さなかった操作は捨てる（相手が描かれなかったときに、後から走らないようにする）
    target.pending = ImGuiKey_None;

    // 直前にフォーカスのあったエディタへ、そのキーが押されたのと同じ操作を送る項目。相手の表に無ければ押せない
    const auto targetItem = [&target](const char* label, ImGuiKeyChord chord) {
      if (ImGui::MenuItem(label, ImGui::GetKeyChordName(chord), false, target.Has(chord))) {
        target.pending = chord;
      }
    };

    if (ImGui::BeginMainMenuBar()) {
      if (ImGui::BeginMenu("File")) {
        SceneManager* sceneManager = SceneManager::GetInstance();
        const std::string& currentScene = sceneManager->GetCurrentSceneName();

        if (ImGui::BeginMenu(ICON_FA_MOUNTAIN_SUN "  Scene")) {
          for (const std::string& name : sceneManager->GetSceneNames()) {
            if (ImGui::MenuItem(name.c_str(), nullptr, name == currentScene)) {
              RequestSceneChange(name);
            }
          }
          ImGui::EndMenu();
        }
        if (ImGui::MenuItem(ICON_FA_ROTATE "  Reload Current Scene", nullptr, false, !currentScene.empty())) {
          RequestSceneChange(currentScene);
        }

        ImGui::Separator();
        targetItem(std::format(ICON_FA_FLOPPY_DISK "  Save{}###Save", target.name.empty() ? "" : std::format(" ({})", target.name)).c_str(), ImGuiMod_Ctrl | ImGuiKey_S);

        ImGui::Separator();
        DrawProjectMenuItems();

        ImGui::Separator();
        ImGui::MenuItem(ICON_FA_GEAR "  Engine Settings...", nullptr, &WindowFlag(Window::EngineSettings));

        ImGui::Separator();
        if (ImGui::MenuItem(ICON_FA_RIGHT_FROM_BRACKET "  Exit", "Alt+F4")) {
          if (ConfirmExit() && pEndFlag_) *pEndFlag_ = true;
        }
        ImGui::EndMenu();
      }

      if (ImGui::BeginMenu("Edit")) {
        // 全エディタで 1 本の履歴。括弧は、次に戻る手を積んだエディタ
        const auto historyItem = [this](const char* label, ImGuiKeyChord chord, bool isUndo) {
          const UndoJournal::Client* client  = undoJournal_.Peek(isUndo);
          const bool                 enabled = undoJournal_.CanApply(isUndo);
          const std::string          text    = std::format("{}{}###{}", label, client ? std::format(" ({})", client->GetName()) : "", label);
          if (ImGui::MenuItem(text.c_str(), ImGui::GetKeyChordName(chord), false, enabled)) {
            historyRequest_ = isUndo ? HistoryCommand::Undo : HistoryCommand::Redo;
          }
          if (client && !enabled && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip("%s cannot be restored now (stop playing first)", client->GetName());
          }
        };
        historyItem(ICON_FA_ROTATE_LEFT "  Undo", ImGuiMod_Ctrl | ImGuiKey_Z, true);
        historyItem(ICON_FA_ROTATE_RIGHT "  Redo", ImGuiMod_Ctrl | ImGuiKey_Y, false);

        ImGui::Separator();
        ImGui::TextDisabled("%s", target.name.empty() ? "No editor focused" : target.name.c_str());
        targetItem(ICON_FA_SCISSORS "  Cut", ImGuiMod_Ctrl | ImGuiKey_X);
        targetItem(ICON_FA_COPY "  Copy", ImGuiMod_Ctrl | ImGuiKey_C);
        targetItem(ICON_FA_PASTE "  Paste", ImGuiMod_Ctrl | ImGuiKey_V);
        targetItem(ICON_FA_CLONE "  Duplicate", ImGuiMod_Ctrl | ImGuiKey_D);
        targetItem(ICON_FA_TRASH_CAN "  Delete", ImGuiKey_Delete);

        ImGui::Separator();
        targetItem(ICON_FA_SQUARE_CHECK "  Select All", ImGuiMod_Ctrl | ImGuiKey_A);
        targetItem(ICON_FA_SQUARE "  Deselect All", ImGuiKey_Escape);
        ImGui::EndMenu();
      }

      if (ImGui::BeginMenu("View")) {
        // 項目の名前とアイコンは、開くウィンドウのタブと同じ物を出す
        ImGui::SeparatorText("Main Windows");
        ImGui::MenuItem(WindowTitle::kDebugViewport, "F1", &WindowFlag(Window::DebugViewport));
        ImGui::MenuItem(WindowTitle::kSceneHierarchy, "F2", &WindowFlag(Window::SceneHierarchy));
        ImGui::MenuItem(WindowTitle::kInspector, "F3", &WindowFlag(Window::Inspector));
        ImGui::MenuItem(WindowTitle::kGameViewport, "F4", &WindowFlag(Window::GameViewport));
        ImGui::MenuItem(WindowTitle::kConsole, "F5", &WindowFlag(Window::Console));
        ImGui::MenuItem(WindowTitle::kPerformance, "F6", &WindowFlag(Window::Performance));
        ImGui::MenuItem(WindowTitle::kAssets, nullptr, &WindowFlag(Window::Assets));
        ImGui::SeparatorText("Editors");
        ImGui::MenuItem(WindowTitle::kParticleEditor, nullptr, &WindowFlag(Window::ParticleEditor));
        ImGui::MenuItem(WindowTitle::kPrimitiveEditor, nullptr, &WindowFlag(Window::PrimitiveEditor));
        ImGui::MenuItem(WindowTitle::kMaterialEditor, nullptr, &WindowFlag(Window::MaterialEditor));
        ImGui::MenuItem(WindowTitle::kShaderEditor, nullptr, &WindowFlag(Window::ShaderEditor));
        ImGui::MenuItem(WindowTitle::kRenderPipeline, nullptr, &WindowFlag(Window::RenderPipeline));
        ImGui::MenuItem(WindowTitle::kPostEffectEditor, nullptr, &WindowFlag(Window::PostEffect));
        ImGui::MenuItem(WindowTitle::kUIEditor, nullptr, &WindowFlag(Window::UIEditor));
        ImGui::MenuItem(WindowTitle::kCameraAnimationEditor, nullptr, &WindowFlag(Window::CameraAnimationEditor));
        ImGui::MenuItem(WindowTitle::kAnimationEditor, nullptr, &WindowFlag(Window::AnimationEditor));
        ImGui::MenuItem(WindowTitle::kBehaviorTreeEditor, nullptr, &WindowFlag(Window::BehaviorTreeEditor));
        ImGui::SeparatorText("Debug Windows");
        ImGui::MenuItem(WindowTitle::kInputDebug, nullptr, &WindowFlag(Window::InputDebug));
        ImGui::MenuItem(WindowTitle::kCollisionDebug, nullptr, &WindowFlag(Window::CollisionDebug));
        ImGui::MenuItem(WindowTitle::kNetwork, nullptr, &WindowFlag(Window::Network));
        ImGui::SeparatorText("Layout");
        if (ImGui::MenuItem(ICON_FA_TABLE_COLUMNS "  Show Main Windows", "F10")) {
          for (Window window : kMainWindows) {
            WindowFlag(window) = true;
          }
        }
        if (ImGui::MenuItem(ICON_FA_EYE_SLASH "  Toggle Main Windows", "F12")) {
          for (Window window : kMainWindows) {
            ToggleWindow(window);
          }
        }
        ImGui::EndMenu();
      }

      if (ImGui::BeginMenu("Debug")) {
        if (ImGui::MenuItem(ICON_FA_HAMMER "  Compile Scripts", "Ctrl+B", false, !scriptCompiler_.IsCompiling())) {
          scriptCompiler_.Compile();
        }
        ImGui::Separator();

        bool paused = FrameTimer::GetInstance()->IsPaused();
        if (ImGui::MenuItem("Pause", "F7", &paused)) {
          SetGamePaused(paused);
        }
        if (ImGui::MenuItem("Step Frame", "F8")) {
          StepFrame();
        }
        ImGui::Separator();

        PhysicsWorld* physics = PhysicsWorld::GetInstance();
        bool colliderVisible = physics->IsDebugDrawEnabled();
        if (ImGui::MenuItem("Collider Visibility", nullptr, &colliderVisible)) {
          physics->SetDebugDrawEnabled(colliderVisible);
        }

        ShadowRenderer* shadow = ShadowRenderer::GetInstance();
        bool shadowEnabled = shadow->IsEnabled();
        if (ImGui::MenuItem("Shadows", nullptr, &shadowEnabled)) {
          shadow->SetEnabled(shadowEnabled);
        }

        if (ImGui::BeginMenu("Time Scale")) {
          FrameTimer* timer = FrameTimer::GetInstance();
          for (float preset : EngineSettingsWindow::kTimeScalePresets) {
            if (ImGui::MenuItem(std::format("x{}", preset).c_str(), nullptr, timer->GetTimeScale() == preset)) {
              timer->SetTimeScale(preset);
            }
          }
          ImGui::EndMenu();
        }

        bool fullScreen = WinApp::GetInstance()->IsFullScreen();
        if (ImGui::MenuItem("Fullscreen", "F11", &fullScreen)) {
          engineSettings_.SetFullScreen(fullScreen);
        }
        ImGui::EndMenu();
      }

      if (ImGui::BeginMenu("Help")) {
        ImGui::MenuItem("ImGui Demo", nullptr, &WindowFlag(Window::ImGuiDemo));
        ImGui::MenuItem("ImGui Metrics", nullptr, &WindowFlag(Window::ImGuiMetrics));
        ImGui::Separator();
        ImGui::MenuItem("About & Shortcuts", nullptr, &WindowFlag(Window::About));
        ImGui::EndMenu();
      }

      static const std::string engineName = std::format("TakoEngine {} ({})", Project::GetEngineVersion(), Project::GetConfigurationName());
      ImGui::SetCursorPosX((ImGui::GetWindowWidth() - ImGui::CalcTextSize(engineName.c_str()).x) * 0.5f);
      ImGui::TextDisabled("%s", engineName.c_str());

      DrawFrameStats();

      ImGui::EndMainMenuBar();
    }
  }

  void DebugUIManager::DrawFrameStats() {
    constexpr const char* kPausedText  = "PAUSED";
    constexpr const char* kRebuildText = "REBUILD REQUIRED";
    constexpr const char* kCompileText = "COMPILING";
    const std::string     updateText   = updateChecker_.GetNewVersion().empty() ? std::string() : "UPDATE " + updateChecker_.GetNewVersion();

    const float       fps               = FrameTimer::GetInstance()->GetFPS();
    const bool        isPaused          = FrameTimer::GetInstance()->IsPaused();
    const bool        isRebuildRequired = engineSettings_.IsRebuildRequired();
    const bool        isCompiling       = scriptCompiler_.IsCompiling();
    const std::string fpsText           = std::format("FPS {:.1f}", fps);
    const std::string msText            = std::format("{:.1f} ms", fps > 0.0f ? 1000.0f / fps : 0.0f);

    // 右寄せのため描画するアイテムの合計幅を先に求める（各アイテムの後ろには ItemSpacing が入る）
    const float spacing = ImGui::GetStyle().ItemSpacing.x;
    float width = ImGui::CalcTextSize(fpsText.c_str()).x + spacing + MenuBarSeparatorWidth() + ImGui::CalcTextSize(msText.c_str()).x;
    if (isRebuildRequired) {
      width += ImGui::CalcTextSize(kRebuildText).x + spacing + MenuBarSeparatorWidth();
    }
    if (isPaused) {
      width += ImGui::CalcTextSize(kPausedText).x + spacing + MenuBarSeparatorWidth();
    }
    if (isCompiling) {
      width += ImGui::CalcTextSize(kCompileText).x + spacing + MenuBarSeparatorWidth();
    }
    if (!updateText.empty()) {
      width += ImGui::CalcTextSize(updateText.c_str()).x + spacing + MenuBarSeparatorWidth();
    }
    ImGui::SetCursorPosX(ImGui::GetWindowWidth() - width - kMenuBarRightInset);

    const EditorColors& colors = GetEditorColors();
    if (isRebuildRequired) {
      ImGui::TextColored(colors.warning, "%s", kRebuildText);
      ImGui::SetItemTooltip("Save renamed names in the source files (listed in the Console).\nThe running game keeps the old names until you rebuild and restart");
      MenuBarSeparator();
    }
    if (isPaused) {
      ImGui::TextColored(colors.info, "%s", kPausedText);
      MenuBarSeparator();
    }
    if (isCompiling) {
      ImGui::TextColored(colors.info, "%s", kCompileText);
      MenuBarSeparator();
    }
    if (!updateText.empty()) {
      ImGui::TextColored(colors.warning, "%s", updateText.c_str());
      ImGui::SetItemTooltip("A newer TakoEngine release is available.\nClose the editor and run UpdateEngine.bat in the project folder");
      MenuBarSeparator();
    }

    const ImVec4& fpsColor = fps >= 55.0f ? colors.success : fps >= 30.0f ? colors.warning : colors.error;
    ImGui::TextColored(fpsColor, "%s", fpsText.c_str());
    MenuBarSeparator();
    ImGui::TextUnformatted(msText.c_str());
  }

  void DebugUIManager::DrawPlaybackToolbar() {
    const bool  isPaused   = FrameTimer::GetInstance()->IsPaused();
    // ボタン 4 つと、その間の区切り線
    const float groupWidth = ImGui::GetFrameHeight() * 4.0f + ImGui::GetStyle().ItemSpacing.x * 4.0f + 1.0f;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (std::max)(0.0f, (ImGui::GetContentRegionAvail().x - groupWidth) * 0.5f));

    // Edit 中は Play、Play 中は Stop。Stop は遷移中には押せない
    SceneManager* sceneManager = SceneManager::GetInstance();
    const bool    isPlaying    = sceneManager->IsPlaying();
    ImGui::BeginDisabled(isPlaying && !sceneManager->CanStop());
    const bool isPlayToggled = isPlaying
      ? UI::IconButton(ICON_FA_STOP "##Stop", "Stop: back to Edit and restore the scene (F9)", true)
      : UI::IconButton(ICON_FA_PLAY "##Play", "Play from Edit (F9)");
    ImGui::EndDisabled();
    if (isPlayToggled) {
      TogglePlay();
    }
    ImGui::SameLine();

    const bool isToggled = isPaused
      ? UI::IconButton(ICON_FA_PLAY "##Resume", "Resume (F7)", true)
      : UI::IconButton(ICON_FA_PAUSE "##Pause", "Pause (F7)");
    if (isToggled) {
      SetGamePaused(!isPaused);
    }

    ImGui::SameLine();
    if (UI::IconButton(ICON_FA_FORWARD_STEP "##Step", "Step (F8)")) {
      StepFrame();
    }

    UI::ToolbarSeparator();
    const bool isCompiling = scriptCompiler_.IsCompiling();
    ImGui::BeginDisabled(isCompiling);
    if (UI::IconButton(ICON_FA_HAMMER "##Compile", isCompiling ? "Compiling the scripts..." : "Compile the scripts and reload (Ctrl+B)")) {
      scriptCompiler_.Compile();
    }
    ImGui::EndDisabled();
  }

  void DebugUIManager::DrawCompileProgress() {
    if (!scriptCompiler_.IsCompiling()) {
      return;
    }
    UI::ProgressToast("##CompileProgress", ICON_FA_HAMMER "  Compiling scripts", static_cast<float>(scriptCompiler_.GetElapsedSeconds()), scriptCompiler_.GetCurrentStep().c_str());
  }

  void DebugUIManager::SetGamePaused(bool paused) {
    FrameTimer* timer = FrameTimer::GetInstance();
    if (timer->IsPaused() == paused) {
      return;
    }
    timer->SetPaused(paused);
    Audio::GetInstance()->SetPaused(paused);
    AddLog(paused ? "Game paused" : "Game resumed", LogType::Info);
  }

  void DebugUIManager::StepFrame() {
    SetGamePaused(true);
    FrameTimer::GetInstance()->RequestStep();
  }

  void DebugUIManager::TogglePlay() {
    SceneManager* sceneManager = SceneManager::GetInstance();
    if (sceneManager->IsPlaying()) {
      if (sceneManager->CanStop()) {
        sceneManager->RequestStop();
        AddLog("Stop: back to Edit", LogType::Info);
      }
    } else {
      // スクリプトが Play 中に落ちても、Edit の未保存の変更が残るようにする
      sceneEditor_.SaveRecovery();
      sceneManager->RequestPlay();
      AddLog("Play", LogType::Info);
    }
  }

  void DebugUIManager::DrawSceneHierarchy() {
    ImGui::Begin(WindowTitle::kSceneHierarchy, &WindowFlag(Window::SceneHierarchy));

    SceneManager*      sceneManager = SceneManager::GetInstance();
    const std::string& currentScene = sceneManager->GetCurrentSceneName();
    const bool         isPlaying    = sceneManager->IsPlaying();
    const char*        modeText     = isPlaying ? ICON_FA_PLAY "  Play" : ICON_FA_PEN "  Edit";

    // シーンの切り替え（選ぶと切り替わる）と、右端に Edit / Play の印
    ImGui::SetNextItemWidth(-(ImGui::CalcTextSize(modeText).x + ImGui::GetStyle().ItemSpacing.x));
    if (ImGui::BeginCombo("##Scene", std::format(ICON_FA_MOUNTAIN_SUN "  {}", currentScene).c_str())) {
      for (const std::string& name : sceneManager->GetSceneNames()) {
        if (ImGui::Selectable(name.c_str(), name == currentScene)) {
          RequestSceneChange(name);
        }
      }
      ImGui::EndCombo();
    }
    else {
      ImGui::SetItemTooltip("Current scene. Pick another one to switch (the current one reloads)");
    }
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(isPlaying ? GetEditorColors().success : ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled), "%s", modeText);
    ImGui::SetItemTooltip(isPlaying ? "Playing. Changes are discarded on Stop" : "Editing: the game update is stopped");

    sceneEditor_.DrawHierarchy();

    ImGui::End();
  }

  void DebugUIManager::RequestSceneChange(const std::string& sceneName) {
    AddLog("Scene change requested: " + sceneName, LogType::Info);
    SceneManager::GetInstance()->ChangeScene(sceneName);
  }

  void DebugUIManager::DrawInspector() {
    ImGui::Begin(WindowTitle::kInspector, &WindowFlag(Window::Inspector));

    if (sceneEditor_.HasSelection()) {
      sceneEditor_.DrawInspector();
    }
    else {
      ImGui::TextDisabled("Select an actor in the Scene Hierarchy");
    }

    ImGui::End();
  }

  void DebugUIManager::DrawConsole() {
    ImGui::Begin(WindowTitle::kConsole, &WindowFlag(Window::Console));

    // 種類ごとの表示：アイコン・色・表示するか（LogType の順）
    struct LogStyle {
      const char* icon;
      ImVec4      color;
      bool*       isShown;
      const char* name;
    };
    const EditorColors& colors = GetEditorColors();
    const LogStyle logStyles[] = {
      { ICON_FA_CIRCLE_INFO,          ImGui::GetStyleColorVec4(ImGuiCol_Text), &showInfo_,    "Info" },
      { ICON_FA_TRIANGLE_EXCLAMATION, colors.warning,                          &showWarning_, "Warning" },
      { ICON_FA_CIRCLE_XMARK,         colors.error,                            &showError_,   "Error" },
    };
    static_assert(std::size(logStyles) == std::tuple_size_v<decltype(logCounts_)>);

    if (UI::IconButton(ICON_FA_TRASH_CAN, "Clear")) {
      ClearLogs();
    }
    ImGui::SameLine();
    UI::IconToggle(ICON_FA_LAYER_GROUP, "Collapse: show identical logs as one line with a count", &isCollapsed_);
    UI::ToolbarSeparator();
    for (size_t i = 0; i < std::size(logStyles); ++i) {
      const LogStyle& logStyle = logStyles[i];
      if (i > 0) {
        ImGui::SameLine();
      }
      // 件数を種類の色にすると ON の背景の上で読めないテーマがあるので、アイコンだけ種類の色にする。ボタンの文字は 1 色なので、中身は自分で描く
      const std::string count     = std::to_string(logCounts_[i]);
      const ImVec2      padding   = ImGui::GetStyle().FramePadding;
      const float       iconWidth = ImGui::CalcTextSize(logStyle.icon).x + ImGui::GetStyle().ItemInnerSpacing.x;
      ImGui::PushStyleColor(ImGuiCol_Button, *logStyle.isShown ? colors.toggleOn : ImGui::GetStyleColorVec4(ImGuiCol_Button));
      if (ImGui::Button(std::format("###{}", logStyle.name).c_str(), ImVec2(iconWidth + ImGui::CalcTextSize(count.c_str()).x + padding.x * 2.0f, 0.0f))) {
        *logStyle.isShown = !*logStyle.isShown;
      }
      ImGui::PopStyleColor();
      ImGui::SetItemTooltip("Show %s", logStyle.name);
      const ImVec2 textPos(ImGui::GetItemRectMin().x + padding.x, ImGui::GetItemRectMin().y + padding.y);
      ImGui::GetWindowDrawList()->AddText(textPos, ImGui::GetColorU32(logStyle.color), logStyle.icon);
      ImGui::GetWindowDrawList()->AddText(ImVec2(textPos.x + iconWidth, textPos.y), ImGui::GetColorU32(ImGuiCol_Text), count.c_str());
    }
    ImGui::SameLine();
    // 右端の自動スクロールのボタンの分を残す
    ImGui::SetNextItemWidth(-(ImGui::GetFrameHeight() + ImGui::GetStyle().ItemSpacing.x));
    if (ImGui::InputTextWithHint("##Filter", ICON_FA_MAGNIFYING_GLASS "  Filter (\"a,b\" = OR, \"-a\" = exclude)", consoleFilter_.InputBuf, IM_ARRAYSIZE(consoleFilter_.InputBuf))) {
      consoleFilter_.Build();
    }
    ImGui::SameLine();
    UI::IconToggle(ICON_FA_ANGLES_DOWN, "Auto scroll: follow new logs while the view is at the bottom", &autoScroll_);

    ImGui::BeginChild("ScrollingRegion", ImVec2(0, 0), ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar);

    const auto drawLog = [&](const LogEntry& log) {
      const LogStyle& logStyle = logStyles[static_cast<size_t>(log.type)];
      if (!*logStyle.isShown || !consoleFilter_.PassFilter(log.message.c_str())) {
        return;
      }
      // ponytail: 1 行 1 アイテムにするため、時刻と回数も種類の色で出す。時刻だけ薄くするなら行を分け、ImGuiListClipper で見える行だけ描く
      if (log.count > 1) {
        ImGui::TextColored(logStyle.color, "%s  %s  %s  (%d)", logStyle.icon, log.timestamp.c_str(), log.message.c_str(), log.count);
      }
      else {
        ImGui::TextColored(logStyle.color, "%s  %s  %s", logStyle.icon, log.timestamp.c_str(), log.message.c_str());
      }
      if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
        OpenLogLocation(log.message);
      }
    };

    if (isCollapsed_) {
      std::ranges::for_each(collapsedLogs_, drawLog);
    }
    else {
      std::ranges::for_each(consoleLogs_, drawLog);
    }

    // 一番下を見ているときだけ追う（上へ戻して読んでいる間は動かさない）
    if (autoScroll_ && ImGui::GetScrollY() >= ImGui::GetScrollMaxY()) {
      ImGui::SetScrollHereY(1.0f);
    }

    ImGui::EndChild();
    ImGui::End();
  }

  void DebugUIManager::DrawPerformance() {
    ImGui::Begin(WindowTitle::kPerformance, &WindowFlag(Window::Performance));

    float fps = FrameTimer::GetInstance()->GetFPS();
    float frameTime = 1000.0f / fps;

    UI::Value("FPS", "%.1f", fps);
    UI::Value("Frame Time", "%.2f ms", frameTime);

    // FPS グラフ
    fpsHistory_[fpsHistoryIndex_] = fps;
    fpsHistoryIndex_ = (fpsHistoryIndex_ + 1) % 100;

    ImGui::PlotLines("##FPS History", fpsHistory_, 100, fpsHistoryIndex_,
      nullptr, 0.0f, 120.0f, ImVec2(-FLT_MIN, 80));

    // 統計情報
    float minFPS = 120.0f, maxFPS = 0.0f, avgFPS = 0.0f;
    for (int i = 0; i < 100; i++) {
      if (fpsHistory_[i] > 0) {
        minFPS = (std::min)(minFPS, fpsHistory_[i]);
        maxFPS = (std::max)(maxFPS, fpsHistory_[i]);
        avgFPS += fpsHistory_[i];
      }
    }
    avgFPS /= 100.0f;

    UI::Value("Min / Max / Avg", "%.1f / %.1f / %.1f", minFPS, maxFPS, avgFPS);

    // FPS の上限や VSync の待ちを除いた、実際に掛かった時間
    if (ImGui::CollapsingHeader("Frame Time", ImGuiTreeNodeFlags_DefaultOpen)) {
      const FrameTimes& times = Renderer::GetInstance()->GetDX12Basic()->GetProfiler().GetFrameTimes();
      UI::Value("CPU Update", "%.2f ms", times.updateMs);
      UI::Value("CPU Render", "%.2f ms", times.recordMs);
      ImGui::SetItemTooltip("Time to record the draw commands of a frame");
      UI::Value("GPU", "%.2f ms", times.gpuMs);
      ImGui::SetItemTooltip("Time the GPU takes to run the commands of a frame (see Render Pipeline > Frame)");
      UI::Value("Wait for GPU", "%.2f ms", times.gpuWaitMs);
      ImGui::SetItemTooltip("The CPU waits here until the GPU finishes the frame (overlaps GPU).\nIt can be much longer than GPU when VSync is on");
      UI::Value("Idle", "%.2f ms", times.idleMs);
      ImGui::SetItemTooltip("Waiting for the FPS limit, and the time Present takes");
      ImGui::TextDisabled("Averages over the last 0.5 s");
    }

    // 更新の内訳（一番外の行の合計と Other を足すと、CPU Update になる）
    if (ImGui::CollapsingHeader("CPU Update", ImGuiTreeNodeFlags_DefaultOpen)) {
      const FrameProfiler& profiler = Renderer::GetInstance()->GetDX12Basic()->GetProfiler();
      if (!profiler.IsEnabled()) {
        ImGui::TextDisabled("Measure is off (Render Pipeline > Frame)");
      }
      else if (ImGui::BeginTable("Steps##CpuUpdate", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV)) {
        ImGui::TableSetupColumn("Step", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Count", ImGuiTableColumnFlags_WidthFixed, 60.0f);
        ImGui::TableSetupColumn("CPU ms", ImGuiTableColumnFlags_WidthFixed, 70.0f);
        ImGui::TableHeadersRow();
        for (const ProfileSample& sample : profiler.GetCpuSamples()) {
          ImGui::TableNextRow();
          ImGui::TableNextColumn();
          // Indent(0) は既定の幅で字下げするので、深さ 0 では呼ばない
          const float indent = ImGui::GetStyle().IndentSpacing * static_cast<float>(sample.depth);
          if (indent > 0.0f) {
            ImGui::Indent(indent);
          }
          ImGui::TextUnformatted(sample.label.c_str());
          if (indent > 0.0f) {
            ImGui::Unindent(indent);
          }
          ImGui::TableNextColumn();
          // 個数を渡さない区間は空欄。期間の途中で増減すると平均が半端になるので、そのときだけ小数を出す
          if (sample.count > 0.0f) {
            ImGui::Text(std::abs(sample.count - std::round(sample.count)) < 0.05f ? "%.0f" : "%.1f", sample.count);
          }
          ImGui::TableNextColumn();
          ImGui::Text("%.3f", sample.cpuMs);
        }

        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextDisabled("Other");
        ImGui::SetItemTooltip("Input, audio, window messages and everything else outside the steps above");
        ImGui::TableNextColumn();
        ImGui::TableNextColumn();
        ImGui::Text("%.3f", profiler.GetFrameTimes().otherUpdateMs);
        ImGui::EndTable();
      }
    }

    if (ImGui::CollapsingHeader("Resources", ImGuiTreeNodeFlags_DefaultOpen)) {
      // index 0 は無効番兵のため使用可能数は最大数 - 1
      auto drawHeapUsage = [](const char* label, uint32_t allocated, uint32_t max) {
        const uint32_t usable = max - 1;
        ImGui::ProgressBar(static_cast<float>(allocated) / static_cast<float>(usable), ImVec2(-FLT_MIN, 0.0f),
          std::format("{}: {} / {}", label, allocated, usable).c_str());
      };
      drawHeapUsage("SRV", SrvManager::GetInstance()->GetAllocatedCount(), SrvManager::kMaxSRVCount);
      drawHeapUsage("RTV", RtvManager::GetInstance()->GetAllocatedCount(), RtvManager::kMaxRTVCount);
      drawHeapUsage("DSV", DsvManager::GetInstance()->GetAllocatedCount(), DsvManager::kMaxDSVCount);

      ImGui::Separator();
      UI::Value("Textures", "%zu", TextureManager::GetInstance()->GetLoadedTextureCount());
      UI::Value("Models", "%zu", ModelManager::GetInstance()->GetLoadedModelCount());
      UI::Value("Physics Bodies", "%zu", PhysicsWorld::GetInstance()->GetBodyCount());

      GPUParticle* particle = GPUParticle::GetInstance();
      UI::Value("Emitters", "%u", particle->GetEmitterCount());
      UI::Value("Particles", "%u / %u", particle->GetActiveParticleCount(), GPUParticle::GetMaxParticleCount());
    }

    ImGui::End();
  }

  void DebugUIManager::DrawGameViewport() {
    // 毎フレームリセット（折りたたみ/非表示タブ時は hover 無しのまま）
    isGameViewportHovered_ = false;
    Input::GetInstance()->SetGameView({}, {});

    // Begin が false（折りたたみ等）の場合は中身を描かない。Begin/End は対で必ず呼ぶ
    if (ImGui::Begin(WindowTitle::kGameViewport, &WindowFlag(Window::GameViewport))) {
      DrawPlaybackToolbar();

      // ウィンドウの利用可能サイズを取得（ツールバーの下の残り領域）
      ImVec2 availableSize = ImGui::GetContentRegionAvail();

      // クライアント領域のアスペクト比を計算
      float aspectRatio = static_cast<float>(WinApp::clientWidth) / static_cast<float>((std::max)(WinApp::clientHeight, 1));

      // アスペクト比を維持したサイズを計算
      ImVec2 imageSize;
      float availableAspect = availableSize.x / availableSize.y;

      if (availableAspect > aspectRatio) {
        imageSize.y = availableSize.y;
        imageSize.x = imageSize.y * aspectRatio;
      }
      else {
        imageSize.x = availableSize.x;
        imageSize.y = imageSize.x / aspectRatio;
      }

      // 画像を中央に配置
      ImVec2 cursorPos = ImGui::GetCursorPos();
      cursorPos.x += (availableSize.x - imageSize.x) * 0.5f;
      cursorPos.y += (availableSize.y - imageSize.y) * 0.5f;
      ImGui::SetCursorPos(cursorPos);

      // ゲーム画面を表示
      uint32_t srvIndex = RenderPipeline::GetInstance()->GetFinalSrvIndex();
      D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle = SrvManager::GetInstance()->GetGPUDescriptorHandle(srvIndex);
      ImGui::Image((ImTextureID)gpuHandle.ptr, imageSize);
      const ImVec2 imageMin = ImGui::GetItemRectMin();
      const ImVec2 imageMax = ImGui::GetItemRectMax();

      // ゲーム画像の上にカーソルがあるか（レターボックス余白・タイトルバーは除外）
      const bool isImageHovered = ImGui::IsItemHovered();

      // UI Editor のギズモがマウスを使う間は、ゲームへクリックを渡さない
      const bool isGizmoCapturing = uiLayoutEditor_.DrawViewportOverlay(imageMin, imageMax);
      isGameViewportHovered_ = isImageHovered && !isGizmoCapturing;

      const ImVec2 windowMin = ImGui::GetMainViewport()->Pos;
      Input::GetInstance()->SetGameView({ imageMin.x - windowMin.x, imageMin.y - windowMin.y }, { imageSize.x, imageSize.y });
    }

    ImGui::End();
  }

  bool DebugUIManager::IsCursorOverGameView() const {
    // GameViewport 表示中: ゲーム画像上にカーソルがあるか
    if (IsWindowVisible(Window::GameViewport)) {
      return isGameViewportHovered_;
    }
    // 非表示(フルスクリーン直描画)中: いずれの ImGui ウィンドウにもカーソルが無いか
    return !ImGui::GetIO().WantCaptureMouse;
  }

  void DebugUIManager::DrawInputDebug() {
    ImGui::Begin(WindowTitle::kInputDebug, &WindowFlag(Window::InputDebug));

    // ゲームパッド情報
    if (ImGui::CollapsingHeader("GamePad", ImGuiTreeNodeFlags_DefaultOpen)) {
      Input* input = Input::GetInstance();
      bool connected = input->IsConnect();

      if (connected) {
        ImGui::TextColored(GetEditorColors().success, "GamePad: Connected");

        // スティック値
        Vector2 leftStick = input->GetLeftStick();
        Vector2 rightStick = input->GetRightStick();

        ImGui::Text("Left Stick:");
        ImGui::SameLine(100);
        ImGui::ProgressBar((leftStick.x + 1.0f) * 0.5f, ImVec2(100, 0), "X");
        ImGui::SameLine();
        ImGui::ProgressBar((leftStick.y + 1.0f) * 0.5f, ImVec2(100, 0), "Y");

        ImGui::Text("Right Stick:");
        ImGui::SameLine(100);
        ImGui::ProgressBar((rightStick.x + 1.0f) * 0.5f, ImVec2(100, 0), "X");
        ImGui::SameLine();
        ImGui::ProgressBar((rightStick.y + 1.0f) * 0.5f, ImVec2(100, 0), "Y");

        // トリガー値
        float leftTrigger = input->GetLeftTrigger();
        float rightTrigger = input->GetRightTrigger();

        ImGui::Text("Triggers:");
        ImGui::SameLine(100);
        ImGui::ProgressBar(leftTrigger / 255.0f, ImVec2(100, 0), "L");
        ImGui::SameLine();
        ImGui::ProgressBar(rightTrigger / 255.0f, ImVec2(100, 0), "R");

        // ボタン状態
        ImGui::Text("Buttons:");
        const char* buttonNames[] = {
            "A", "B", "X", "Y",
            "Up", "Down", "Left", "Right",
            "LB", "RB", "L3", "R3",
            "Start", "Back"
        };

        for (int i = 0; i < GamepadButton::COUNT; i++) {
          if (i > 0 && i % 4 != 0) ImGui::SameLine();
          bool pressed = input->PushButton(GamepadButton::ALL[i]);
          if (pressed) {
            ImGui::TextColored(GetEditorColors().success, "[%s]", buttonNames[i]);
          }
          else {
            ImGui::Text("[%s]", buttonNames[i]);
          }
        }
      }
      else {
        ImGui::TextColored(GetEditorColors().error, "GamePad: Not Connected");
      }
    }

    // マウス情報
    if (ImGui::CollapsingHeader("Mouse")) {
      Vector2 mousePos = Input::GetInstance()->GetMousePos();
      ImGui::Text("Position: (%.0f, %.0f)", mousePos.x, mousePos.y);

      bool leftClick = Input::GetInstance()->PushMouse(0);
      bool rightClick = Input::GetInstance()->PushMouse(1);
      bool middleClick = Input::GetInstance()->PushMouse(2);

      ImGui::Text("Buttons: ");
      ImGui::SameLine();
      if (leftClick) ImGui::TextColored(GetEditorColors().success, "[L]");
      else ImGui::Text("[L]");
      ImGui::SameLine();
      if (rightClick) ImGui::TextColored(GetEditorColors().success, "[R]");
      else ImGui::Text("[R]");
      ImGui::SameLine();
      if (middleClick) ImGui::TextColored(GetEditorColors().success, "[M]");
      else ImGui::Text("[M]");
    }

    ImGui::End();
  }

  void DebugUIManager::AddLog(const std::string& message, LogType type) {
    OutputDebugStringA((message + "\n").c_str());
    PushLog(message, type);
  }

  void DebugUIManager::PushLog(const std::string& message, LogType type) {
    LogEntry entry;
    entry.type = type;
    entry.message = message;
    entry.timestamp = GetCurrentTimestamp();

    ++logCounts_[static_cast<size_t>(type)];

    // 種類と文字が同じログは、最初に出た行の回数を増やして、時刻を今のログの物にする。まとめた一覧も、上限を超えたら最初に出た行から消す
    const auto [same, isNew] = collapsedIndex_.try_emplace({ type, message });
    if (isNew) {
      same->second = collapsedLogs_.insert(collapsedLogs_.end(), entry);
      if (collapsedLogs_.size() > static_cast<size_t>(maxConsoleLogs_)) {
        collapsedIndex_.erase(std::pair{ collapsedLogs_.front().type, collapsedLogs_.front().message });
        collapsedLogs_.pop_front();
      }
    }
    else {
      ++same->second->count;
      same->second->timestamp = entry.timestamp;
    }

    consoleLogs_.push_back(entry);

    // 最大数を超えたら古いログを削除
    if (consoleLogs_.size() > static_cast<size_t>(maxConsoleLogs_)) {
      consoleLogs_.erase(consoleLogs_.begin());
    }
  }

  void DebugUIManager::RunLogSelfTest() {
    // A, B, A の順でも A は 1 行にまとまり、種類が違えば別の行になる
    PushLog("A", LogType::Info);
    PushLog("B", LogType::Info);
    PushLog("A", LogType::Info);
    PushLog("A", LogType::Warning);
    assert(consoleLogs_.size() == 4 && collapsedLogs_.size() == 3 && collapsedLogs_.front().count == 2);
    assert(logCounts_[static_cast<size_t>(LogType::Info)] == 3 && logCounts_[static_cast<size_t>(LogType::Warning)] == 1);
    ClearLogs();
    assert(consoleLogs_.empty() && collapsedLogs_.empty() && collapsedIndex_.empty() && logCounts_[0] == 0);

    // 上限を超えると最初に出た行から消え、消えた行と同じログは新しい行になる
    const int maxLogs = std::exchange(maxConsoleLogs_, 2);
    for (const char* message : { "A", "B", "C", "A" }) {
      PushLog(message, LogType::Info);
    }
    assert(collapsedLogs_.size() == 2 && collapsedIndex_.size() == 2 && collapsedLogs_.front().message == "C" && collapsedLogs_.back().count == 1);
    maxConsoleLogs_ = maxLogs;
    ClearLogs();
  }

  void DebugUIManager::ClearLogs() {
    consoleLogs_.clear();
    collapsedLogs_.clear();
    collapsedIndex_.clear();
    logCounts_.fill(0);
  }

  std::string DebugUIManager::GetCurrentTimestamp() {
    auto localNow = std::chrono::current_zone()->to_local(std::chrono::system_clock::now());
    return std::format("{:%H:%M:%S}", std::chrono::floor<std::chrono::seconds>(localNow));
  }

  void DebugUIManager::DrawCollisionDebug() {
    ImGui::Begin(WindowTitle::kCollisionDebug, &WindowFlag(Window::CollisionDebug));

    PhysicsWorld* physics = PhysicsWorld::GetInstance();

    EngineSettingsWindow::DrawPhysicsDebugDraw();

    if (ImGui::CollapsingHeader("Statistics", ImGuiTreeNodeFlags_DefaultOpen)) {
      const PhysicsWorld::WorldStats stats = physics->GetWorldStats();
      UI::Value("Bodies", "%zu", stats.bodyCount);
      UI::Value("In World", "%zu", stats.enabledCount);
      UI::Value("Awake", "%u", stats.awakeCount);
      UI::Value("Touching Pairs", "%zu", stats.touchingPairCount);
      UI::Value("Debug Lines", "%u / %u", physics->GetDebugLineCount(), LineRenderer::kLineMaxCount);

      // 層ごとのボディの数
      for (uint32_t layer = 0; layer < PhysicsWorld::kMaxLayers; ++layer) {
        if (stats.layerBodyCounts[layer] > 0) {
          ImGui::Text("  %02u %s: %u", layer, physics->GetLayerLabel(layer).c_str(), stats.layerBodyCounts[layer]);
        }
      }
    }

    if (ImGui::CollapsingHeader("Collision Masks")) {
      // 名前のある層の、当たる組（マスクは対称なので layerA <= layerB の組だけ）
      const uint32_t namedCount = static_cast<uint32_t>(physics->GetLayerNames().size());
      std::vector<std::pair<uint32_t, uint32_t>> collisionPairs;
      for (uint32_t layerA = 0; layerA < namedCount; ++layerA) {
        for (uint32_t layerB = layerA; layerB < namedCount; ++layerB) {
          if (physics->CanCollide(layerA, layerB)) {
            collisionPairs.push_back({ layerA, layerB });
          }
        }
      }

      ImGui::TextDisabled("Layers without a name collide with every layer");
      if (collisionPairs.empty()) {
        ImGui::TextDisabled("No named layers collide with each other");
      }
      else {
        for (const auto& [layerA, layerB] : collisionPairs) {
          const std::string labelA = physics->GetLayerLabel(layerA);
          if (layerA == layerB) {
            ImGui::BulletText("%s (self-collision)", labelA.c_str());
          }
          else {
            ImGui::BulletText("%s <-> %s", labelA.c_str(), physics->GetLayerLabel(layerB).c_str());
          }
        }
      }
    }

    // 直前のフレームの値。平均は Performance > CPU Update の Physics の行に出る
    if (ImGui::CollapsingHeader("Last Frame")) {
      const PhysicsWorld::FrameStats& frame = physics->GetFrameStats();
      UI::Value("Steps", "%u", frame.stepCount);
      UI::Value("Step Time", "%.3f ms", frame.stepMs);
      UI::Value("Callbacks", "%u", frame.callbackCount);
      UI::Value("Callback Time", "%.3f ms", frame.callbackMs);
    }

    ImGui::End();
  }

  void DebugUIManager::DrawNetwork() {
    ImGui::SetNextWindowSize(ImVec2(420.0f, 380.0f), ImGuiCond_FirstUseEver);
    ImGui::Begin(WindowTitle::kNetwork, &WindowFlag(Window::Network));

    NetworkManager*                  network = NetworkManager::GetInstance();
    static constexpr std::array      kModeNames{ "Offline", "Server", "Host", "Client" };
    const NetworkManager::Mode       mode    = network->GetMode();
    const NetworkManager::DisconnectReason reason = network->GetLastDisconnectReason();
    UI::Value("Mode", "%s", kModeNames[static_cast<size_t>(mode)]);

    if (network->IsOffline()) {
      if (reason != NetworkManager::DisconnectReason::None) {
        ImGui::TextColored(GetEditorColors().warning, "%s", NetworkManager::ToString(reason));
      }
      static char address[256] = "127.0.0.1";
      static int  port         = NetworkManager::kDefaultPort;
      int         maxPlayers   = static_cast<int>(network->GetMaxPlayers());
      UI::InputText("Address", address, sizeof(address));
      UI::InputInt("Port", &port);
      port = std::clamp(port, 1, 65535);
      if (UI::InputInt("Max Players", &maxPlayers)) {
        network->SetMaxPlayers(static_cast<uint32_t>((std::max)(maxPlayers, 1)));
      }

      const bool isPlaying = SceneManager::GetInstance()->IsPlaying();
      ImGui::BeginDisabled(!isPlaying);
      if (ImGui::Button("Start Host")) {
        network->StartHost(static_cast<uint16_t>(port));
      }
      ImGui::SameLine();
      if (ImGui::Button("Start Server")) {
        network->StartServer(static_cast<uint16_t>(port));
      }
      ImGui::SameLine();
      if (ImGui::Button("Join")) {
        network->StartClient(address, static_cast<uint16_t>(port));
      }
      ImGui::EndDisabled();
      if (!isPlaying) {
        ImGui::TextDisabled("Available in Play");
      }
    }
    else {
      const NetworkManager::Traffic traffic = network->GetTraffic();
      if (mode == NetworkManager::Mode::Client && !network->IsConnected()) {
        UI::Value("Client ID", "%s", "Connecting...");
      }
      else {
        UI::Value("Client ID", "%u", network->GetLocalClientId());
      }
      if (const std::string roomCode = network->GetRoomCode(); !roomCode.empty()) {
        UI::Value("Room Code", "%s", roomCode.c_str());
      }
      UI::Value("Objects", "%zu", network->GetObjectCount());
      UI::Value("Sent", "%.1f KB/s", static_cast<float>(traffic.sentBytes) / 1024.0f);
      UI::Value("Received", "%.1f KB/s", static_cast<float>(traffic.receivedBytes) / 1024.0f);
      if (ImGui::Button("Shutdown")) {
        network->Shutdown();
      }
    }

    if (!network->IsOffline() && ImGui::CollapsingHeader("Connections", ImGuiTreeNodeFlags_DefaultOpen)) {
      constexpr int kColumnCount = 4;
      if (ImGui::BeginTable("##Connections", kColumnCount, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Client ID");
        ImGui::TableSetupColumn("Round Trip");
        ImGui::TableSetupColumn("Scene");
        ImGui::TableSetupColumn("##Disconnect");
        ImGui::TableHeadersRow();
        for (const NetworkManager::ClientInfo& connection : network->GetConnections()) {
          ImGui::PushID(static_cast<int>(connection.id));
          ImGui::TableNextColumn();
          ImGui::Text("%u", connection.id);
          ImGui::TableNextColumn();
          ImGui::Text("%.0f ms", connection.roundTripMs);
          ImGui::TableNextColumn();
          ImGui::TextUnformatted(connection.isSceneLoaded ? "Ready" : "Loading");
          ImGui::TableNextColumn();
          if (network->IsServer() && ImGui::SmallButton("Disconnect")) {
            network->DisconnectClient(connection.id);
          }
          ImGui::PopID();
        }
        ImGui::EndTable();
      }
    }

    if (ImGui::CollapsingHeader("Simulated Conditions", ImGuiTreeNodeFlags_DefaultOpen)) {
      float latencyMs   = network->GetSimulatedLatencyMs();
      float lossPercent = network->GetSimulatedLossRate() * 100.0f;
      bool  isChanged   = UI::SliderFloat("Latency", &latencyMs, 0.0f, 500.0f, "%.0f ms");
      ImGui::SetItemTooltip("Delays everything this PC receives. The round trip is the sum of both PCs");
      isChanged |= UI::SliderFloat("Packet Loss", &lossPercent, 0.0f, 50.0f, "%.0f %%");
      if (isChanged) {
        network->SetSimulatedConditions(latencyMs, lossPercent * 0.01f);
      }
    }

    ImGui::End();
  }

  void DebugUIManager::DrawAbout() {
    // 中身の幅で決まるウィンドウなので、左ラベルの列（ウィンドウの幅の割合）は使わない
    if (ImGui::Begin(WindowTitle::kAbout, &WindowFlag(Window::About), ImGuiWindowFlags_AlwaysAutoResize)) {
      ImGui::Text("TakoEngine %s (DirectX 12)", Project::GetEngineVersion().c_str());
      ImGui::TextDisabled("Project: %s", StringUtility::ConvertString(Project::GetRoot().wstring()).c_str());
      ImGui::TextDisabled("ImGui %s   %d x %d", IMGUI_VERSION, WinApp::clientWidth, WinApp::clientHeight);

      ImGui::SeparatorText("Shortcuts");
      ImGui::TextDisabled("Editor shortcuts work in the focused window. Undo / Redo share one history across all editors.");
      for (const auto& [section, drawTable] : kShortcutSections) {
        const ImGuiTreeNodeFlags flags = section == kShortcutSections[0].first ? ImGuiTreeNodeFlags_DefaultOpen : ImGuiTreeNodeFlags_None;
        if (ImGui::CollapsingHeader(section, flags)) {
          ImGui::PushID(section);
          drawTable();
          ImGui::PopID();
        }
      }
    }
    ImGui::End();
  }

} // namespace Tako