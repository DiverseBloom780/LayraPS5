// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <SDL3/SDL.h>
#include <SDL3/SDL_dialog.h>
#include <imgui.h>

#include <array>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "game_entry.h"
#include "ps5_ui.h"
#include "../core/runtime/layra_runtime.h"
#include "../libs/video_out/video_out_exports.h"

namespace Layra::GUI {

/// The emulator front end, styled after a living-room console:
/// startup animation, health notice, welcome screen, home carousel,
/// library, settings, control centre and power menu.
class MainWindow {
public:
    MainWindow();
    ~MainWindow();

    bool Initialize();
    void RunLoop();
    void Shutdown();

    void ScanForGames(const std::string& directory);
    void LaunchGame(const std::string& path);

private:
    enum class Screen {
        Boot,
        HealthWarning,
        Welcome,
        Home,
        Library,
        Settings,
        Game,
    };

    enum class Overlay {
        None,
        ControlCenter,
        PowerMenu,
        Notifications,
        GameOptions,
        Error,
    };

    enum class SettingsPage {
        System,
        Display,
        Library,
        About,
    };

    using IconFn = void (*)(ImDrawList*, const ImVec2&, float, ImU32, float);

    /// One activatable row in a menu overlay.
    struct MenuRow {
        const char* label = "";
        const char* sub = nullptr;
        IconFn icon = nullptr;
        int action = 0;
        bool enabled = true;
    };

    // --- frame composition -------------------------------------------------
    void RenderShell(float dt);
    void RenderBoot(ImDrawList* dl);
    void RenderHealthWarning(ImDrawList* dl);
    void RenderWelcome(ImDrawList* dl, bool interactive);
    void RenderHome(ImDrawList* dl, bool interactive);
    void RenderHeroBackdrop(ImDrawList* dl);
    void RenderCarousel(ImDrawList* dl, bool interactive);
    void RenderHero(ImDrawList* dl, bool interactive);
    void RenderTopBar(ImDrawList* dl, bool interactive);
    void RenderHints(ImDrawList* dl);
    void RenderRunningPill(ImDrawList* dl, bool interactive);
    void RenderGame(ImDrawList* dl);
    void RenderLibrary(ImDrawList* dl, bool interactive);
    void RenderSettings(ImDrawList* dl, bool interactive);
    void RenderConsole(ImDrawList* dl);
    void RenderOverlays(ImDrawList* dl);
    void RenderControlCenter(ImDrawList* dl);
    void RenderPowerMenu(ImDrawList* dl);
    void RenderNotifications(ImDrawList* dl);
    void RenderGameOptions(ImDrawList* dl);
    void RenderError(ImDrawList* dl);
    void RenderToast(ImDrawList* dl);
    void RenderShutdown(ImDrawList* dl);

    // --- input -------------------------------------------------------------
    void HandleInput();
    void HandleGamepadEvent(const SDL_Event& event);
    void Confirm();
    void Back();
    void Navigate(int delta);
    void ActivateFocused();
    void OpenFocusedGameOptions();
    void OpenOverlay(Overlay overlay);
    void CloseOverlay();
    void OpenControlCenter();

    // --- state transitions -------------------------------------------------
    void SetScreen(Screen screen);
    void StartBootSequence();
    void RestartConsole();
    void OpenError(const std::string& title, const std::string& detail);
    void SelectProfile(int delta);
    void LoadProfileState();
    void SaveProfileState() const;
    std::string ProfileStatePath() const;
    int SettingsItemCount() const;
    void ChangeSettingsPage(int delta);
    void ActivateSetting();

    // --- overlay menus -----------------------------------------------------
    std::vector<MenuRow> ControlCenterRows() const;
    std::vector<MenuRow> PowerMenuRows() const;
    std::vector<MenuRow> GameOptionRows() const;
    void SyncOverlayFocus(const std::vector<MenuRow>& rows);
    void ActivateControlCard(int action);
    void ActivatePowerAction(int action);
    void ActivateGameOption(int action);
    void OpenExecutableDialog();
    void OpenFolderDialog();
    void ConsumePendingFolder();
    void Toast(const std::string& text);
    void ToggleFullscreen();
    void OpenConnectedGamepads();
    void CloseGamepad();
    void PollGamepadState();
    void PollGamepadMenuInput();
    void PumpAudio();
    bool OpenAudioStream();
    void CloseAudioStream();

    // --- widgets -----------------------------------------------------------
    bool PillButton(const char* id, const ImVec2& min, const ImVec2& size,
                    const std::string& label, bool primary, bool enabled = true,
                    bool playGlyph = false, bool focused = false);
    bool IconButton(const char* id, const ImVec2& center, float radius, ImU32 color,
                    IconFn icon, bool interactive);
    bool SettingToggle(const char* id, const ImVec2& min, float width,
                       const std::string& label, const std::string& sub,
                       bool* value, int animationIndex, bool focused = false);
    bool SettingsActionRow(const char* id, const ImVec2& min, float width,
                           const std::string& label, const std::string& sub,
                           const std::string& action, bool enabled = true, bool focused = false);
    ImDrawList* dlForWidget() const;

    // --- runtime integration ----------------------------------------------
    void UpdateFrameTexture();
    void ResetFrameTexture();
    SDL_Texture* ArtTextureFor(const std::string& path);
    void ClearArtTextures();
    static ImTextureID TextureId(SDL_Texture* texture);
    void PollRuntimeTask();
    void ConsumePendingLaunch();
    bool RequestApplicationClose();
    float UiScale() const;
    int CarouselItemCount() const;
    const GameEntry* FocusedGame() const;
    const GameEntry* GameByPath(const std::string& path) const;
    bool IsRuntimeActive() const;
    static void OnOpenFileSelected(void* userdata, const char* const* filelist, int filter);
    static void OnFolderSelected(void* userdata, const char* const* filelist, int filter);

    // --- SDL / ImGui -------------------------------------------------------
    SDL_Window* window_ = nullptr;
    SDL_Renderer* renderer_ = nullptr;
    SDL_Gamepad* gamepad_ = nullptr;
    std::array<uint8_t, 2> touchContactIds_{};
    std::array<bool, 2> touchContactActive_{};
    uint8_t nextTouchContactId_ = 1;
    SDL_AudioStream* audioStream_ = nullptr;
    int stickNavDirection_ = 0;
    uint64_t stickNavNextTick_ = 0;
    std::mutex audioMutex_;
    bool sdlInitialized_ = false;
    bool imguiInitialized_ = false;
    bool isRunning_ = false;
    bool shutdown_ = false;
    bool closeRequested_ = false;
    bool shutdownBlocked_ = false;
    bool fullscreen_ = false;

    Ps5::Fonts fonts_;

    // --- shell state -------------------------------------------------------
    Screen screen_ = Screen::Boot;
    Overlay overlay_ = Overlay::None;
    SettingsPage settingsPage_ = SettingsPage::System;
    float uiTime_ = 0.0f;
    float screenTime_ = 0.0f;
    float overlayAnim_ = 0.0f;
    int overlayFocus_ = 0;
    int overlayFocusAction_ = 0;
    int settingsFocus_ = 0;
    bool focusFolderField_ = false;
    bool bootEnabled_ = true;
    bool showConsole_ = false;
    bool consoleAutoScroll_ = true;
    bool showStats_ = false;
    bool uiInteractive_ = true;

    // --- profiles ----------------------------------------------------------
    struct Profile {
        std::string name;
        std::string tag;
        ImVec4 accent;
    };
    std::array<Profile, 3> profiles_{{
        { "Player 1", "Local user",    ImVec4(0.10f, 0.42f, 0.90f, 1.0f) },
        { "Player 2", "Local user",    ImVec4(0.62f, 0.28f, 0.86f, 1.0f) },
        { "Guest",    "Guest session", ImVec4(0.10f, 0.62f, 0.56f, 1.0f) },
    }};
    int welcomeProfile_ = 0;
    int activeProfile_ = 0;

    // --- library -----------------------------------------------------------
    std::vector<GameEntry> games_;
    std::unordered_map<std::string, SDL_Texture*> artTextures_;
    int focusedItem_ = 0;
    int libraryFocus_ = 0;
    int libraryColumns_ = 4;
    std::vector<int> libraryVisible_;
    bool focusLibrarySearch_ = false;
    bool libraryFocusMoved_ = false;
    int optionsGameIndex_ = -1;
    float carouselScroll_ = 0.0f;
    float libraryScroll_ = 0.0f;
    std::vector<float> tileFocus_;
    ImVec4 ambientTint_ = ImVec4(0.10f, 0.42f, 0.90f, 1.0f);
    std::array<float, 8> toggleAnim_{};
    std::array<char, 512> scanPath_{};
    std::array<char, 256> searchText_{};
    std::string lastScanRoot_;

    ImVec2 optionsAnchorMin_{};
    ImVec2 optionsAnchorMax_{};
    std::string toastText_;
    float toastUntil_ = -100.0f;
    std::string errorTitle_;
    std::string errorDetail_;

    // --- runtime -----------------------------------------------------------
    std::shared_ptr<Core::Runtime::LayraRuntime> runtime_;
    std::shared_ptr<Core::Runtime::RuntimeExecutionTask> executionTask_;
    std::string activeGamePath_;
    std::string activeGameTitle_;
    float gameStartTime_ = 0.0f;
    bool closingGame_ = false;
    std::chrono::steady_clock::time_point closeDeadline_{};

    // --- guest frame -------------------------------------------------------
    SDL_Texture* frameTexture_ = nullptr;
    uint32_t frameTextureWidth_ = 0;
    uint32_t frameTextureHeight_ = 0;
    bool frameTextureBgra_ = true;
    std::shared_ptr<const Libs::VideoOut::FrameSnapshot> displayedFrame_;
};

} // namespace Layra::GUI
