// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "main_window.h"

#include "../../lib/imgui/backends/imgui_impl_sdl3.h"
#include "../../lib/imgui/backends/imgui_impl_sdlrenderer3.h"
#include "../core/loader/param_loader.h"
#include "../core/library/game_library_scanner.h"
#include "../core/audio/audio_out_service.h"
#include "../core/pad/pad_service.h"
#include "../logging/log.h"
#include "image_loader.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <unordered_set>

namespace Layra::GUI {

namespace {

constexpr const char* kVersion = "0.1.0-dev";
constexpr float kCarouselTile = 236.0f;
constexpr float kCarouselGap = 26.0f;

// The native file dialog may outlive the window. Its callback writes here
// instead of dereferencing MainWindow, so closing the app cannot leave it with
// a dangling this pointer.
std::mutex g_pendingLaunchMutex;
std::string g_pendingLaunchPath;
std::mutex g_pendingFolderMutex;
std::string g_pendingFolderPath;

float Clamp01(float value) { return value < 0.0f ? 0.0f : (value > 1.0f ? 1.0f : value); }

float SmoothStep(float edge0, float edge1, float x) {
    if (edge1 <= edge0) return x >= edge1 ? 1.0f : 0.0f;
    const float t = Clamp01((x - edge0) / (edge1 - edge0));
    return t * t * (3.0f - 2.0f * t);
}

float EaseOutCubic(float t) {
    t = Clamp01(t);
    const float inverse = 1.0f - t;
    return 1.0f - inverse * inverse * inverse;
}

std::string Lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

std::string LocalClock() {
    const std::time_t now = std::time(nullptr);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    char buffer[16]{};
    std::strftime(buffer, sizeof(buffer), "%H:%M", &local);
    return buffer;
}

std::string TitleCount(size_t count) {
    return std::to_string(count) + (count == 1 ? " title" : " titles");
}

std::string Monogram(const std::string& title) {
    std::string initials;
    for (char c : title) {
        if (initials.size() >= 2) break;
        const bool boundary = initials.empty() || c == ' ' || c == ':' || c == '-';
        if (boundary && c != ' ' && c != ':' && c != '-') {
            initials.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
        }
    }
    return initials.empty() ? "PS5" : initials;
}

void IconChevronLeft(ImDrawList* dl, const ImVec2& center, float size, ImU32 color, float thickness) {
    Ps5::IconChevron(dl, center, size, color, thickness, true);
}

void IconPlayGlyph(ImDrawList* dl, const ImVec2& center, float size, ImU32 color, float) {
    Ps5::IconPlay(dl, center, size, color);
}

ImU32 LevelColor(Logging::LogLevel level) {
    switch (level) {
        case Logging::LogLevel::Debug:   return IM_COL32(125, 136, 156, 255);
        case Logging::LogLevel::Info:    return IM_COL32(88, 156, 255, 255);
        case Logging::LogLevel::Warning: return IM_COL32(232, 179, 65, 255);
        case Logging::LogLevel::Error:   return IM_COL32(246, 112, 118, 255);
    }
    return IM_COL32(160, 160, 160, 255);
}

} // namespace

MainWindow::MainWindow() = default;

MainWindow::~MainWindow() {
    Shutdown();
}

bool MainWindow::Initialize() {
    // Use SDL's HIDAPI drivers for DualShock 4 / DualSense so touchpad, LED,
    // motion and rumble stay on the native report path.
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS4, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5, "1");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        std::cerr << "SDL_Init Error: " << SDL_GetError() << std::endl;
        return false;
    }
    sdlInitialized_ = true;

    window_ = SDL_CreateWindow("LayraPS5", 1280, 720, SDL_WINDOW_RESIZABLE);
    if (!window_) {
        std::cerr << "SDL_CreateWindow Error: " << SDL_GetError() << std::endl;
        return false;
    }
    SDL_SetWindowMinimumSize(window_, 960, 540);

    renderer_ = SDL_CreateRenderer(window_, nullptr);
    if (!renderer_) {
        std::cerr << "SDL_CreateRenderer Error: " << SDL_GetError() << std::endl;
        return false;
    }
    SDL_SetRenderVSync(renderer_, 1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    imguiInitialized_ = true;

    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.MouseDrawCursor = false;
    Ps5::LoadFonts(fonts_);

    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 0.0f;
    style.ChildRounding = 12.0f;
    style.FrameRounding = 10.0f;
    style.PopupRounding = 12.0f;
    style.ScrollbarRounding = 10.0f;
    style.GrabRounding = 8.0f;
    style.WindowPadding = ImVec2(0.0f, 0.0f);
    style.WindowBorderSize = 0.0f;
    style.ChildBorderSize = 0.0f;
    style.ItemSpacing = ImVec2(10.0f, 8.0f);
    style.AntiAliasedLines = true;
    style.AntiAliasedFill = true;
    style.Colors[ImGuiCol_WindowBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    style.Colors[ImGuiCol_ChildBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    style.Colors[ImGuiCol_PopupBg] = ImVec4(0.04f, 0.055f, 0.085f, 0.98f);
    style.Colors[ImGuiCol_Text] = ImVec4(0.96f, 0.97f, 0.99f, 1.0f);
    style.Colors[ImGuiCol_TextDisabled] = ImVec4(0.44f, 0.48f, 0.56f, 1.0f);
    style.Colors[ImGuiCol_FrameBg] = ImVec4(0.06f, 0.08f, 0.12f, 1.0f);
    style.Colors[ImGuiCol_FrameBgHovered] = ImVec4(0.09f, 0.12f, 0.18f, 1.0f);
    style.Colors[ImGuiCol_FrameBgActive] = ImVec4(0.11f, 0.15f, 0.22f, 1.0f);
    style.Colors[ImGuiCol_ScrollbarBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    style.Colors[ImGuiCol_ScrollbarGrab] = ImVec4(1.0f, 1.0f, 1.0f, 0.16f);
    style.Colors[ImGuiCol_ScrollbarGrabHovered] = ImVec4(1.0f, 1.0f, 1.0f, 0.28f);
    style.Colors[ImGuiCol_ScrollbarGrabActive] = ImVec4(1.0f, 1.0f, 1.0f, 0.38f);
    style.Colors[ImGuiCol_TextSelectedBg] = ImVec4(0.0f, 0.44f, 0.82f, 0.45f);

    ImGui_ImplSDL3_InitForSDLRenderer(window_, renderer_);
    ImGui_ImplSDLRenderer3_Init(renderer_);

    runtime_ = Core::Runtime::LayraRuntime::CreateDefault();

    // Audio is optional: a missing playback device must not block the shell.
    // The service owns the sample-rate ring; this frontend only pumps it once
    // per rendered frame and reports device loss through the checked sink.
    OpenAudioStream();
    if (runtime_->GetAudioOutService()) {
        auto audio = runtime_->GetAudioOutService();
        audio->SetPacingEnabled(true);
        audio->SetClock([]() {
            return static_cast<uint64_t>(std::chrono::duration_cast<
                std::chrono::nanoseconds>(std::chrono::steady_clock::now()
                    .time_since_epoch()).count());
        });
        audio->SetSinkChecked(
            [this](const int16_t* samples, uint64_t frames, uint32_t channels,
                   uint32_t sampleRate) -> bool {
                std::lock_guard<std::mutex> lock(audioMutex_);
                if (!audioStream_ || samples == nullptr || frames == 0) return false;
                const SDL_AudioSpec inputSpec{SDL_AUDIO_S16,
                    static_cast<int>(channels), static_cast<int>(sampleRate)};
                if (!SDL_SetAudioStreamFormat(audioStream_, &inputSpec, nullptr))
                    return false;
                return SDL_PutAudioStreamData(audioStream_, samples,
                    static_cast<int>(frames * channels * sizeof(int16_t)));
            });
    }
    if (runtime_->GetPadService()) {
        runtime_->GetPadService()->SetVibrationSink(
            [this](uint32_t index, uint8_t largeMotor, uint8_t smallMotor) {
                if (index != 0 || !gamepad_) return;
                const Uint16 low = static_cast<Uint16>(largeMotor) * 257u;
                const Uint16 high = static_cast<Uint16>(smallMotor) * 257u;
                SDL_RumbleGamepad(gamepad_, low, high,
                    (largeMotor == 0 && smallMotor == 0) ? 0 : 200);
            });
        runtime_->GetPadService()->SetLightBarSink(
            [this](uint32_t index, uint8_t red, uint8_t green, uint8_t blue) {
                if (index != 0 || !gamepad_) return;
                SDL_SetGamepadLED(gamepad_, red, green, blue);
            });
    }


    LoadProfileState();
    if (!Logging::Log::Instance().FilePath().empty()) {
        LOG_INFO("GUI", "Log file: " + Logging::Log::Instance().FilePath());
    }

    const char* basePath = SDL_GetBasePath(); // SDL-owned; do not free.
    const std::string defaultScan = basePath
        ? std::filesystem::path(basePath).parent_path().string()
        : std::filesystem::current_path().string();
    std::string startupScan = scanPath_[0] != '\0'
        ? std::string(scanPath_.data()) : defaultScan;
    std::error_code scanPathError;
    if (startupScan.empty() ||
        (!std::filesystem::is_directory(startupScan, scanPathError) &&
         !std::filesystem::is_regular_file(startupScan, scanPathError))) {
        startupScan = defaultScan;
        std::snprintf(scanPath_.data(), scanPath_.size(), "%s", defaultScan.c_str());
    }

    OpenConnectedGamepads();
    ScanForGames(startupScan);
    StartBootSequence();

    LOG_INFO("GUI", std::string("LayraPS5 console shell initialized (") + kVersion + ").");
    return true;
}

bool MainWindow::OpenAudioStream() {
    std::lock_guard<std::mutex> lock(audioMutex_);
    if (audioStream_) return true;
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        LOG_WARNING("GUI", std::string("Audio subsystem unavailable: ") + SDL_GetError());
        return false;
    }
    const SDL_AudioSpec deviceSpec{SDL_AUDIO_S16, 2, 48000};
    audioStream_ = SDL_OpenAudioDeviceStream(
        SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &deviceSpec, nullptr, nullptr);
    if (!audioStream_) {
        LOG_WARNING("GUI", std::string("Audio playback unavailable: ") + SDL_GetError());
        return false;
    }
    SDL_ResumeAudioStreamDevice(audioStream_);
    LOG_INFO("GUI", "Audio playback stream opened (S16 stereo 48 kHz).");
    return true;
}

void MainWindow::CloseAudioStream() {
    std::lock_guard<std::mutex> lock(audioMutex_);
    if (!audioStream_) return;
    SDL_DestroyAudioStream(audioStream_);
    audioStream_ = nullptr;
}

void MainWindow::PumpAudio() {
    if (runtime_ && runtime_->GetAudioOutService())
        runtime_->GetAudioOutService()->Pump();
}

void MainWindow::PollGamepadState() {
    if (!runtime_ || !runtime_->GetPadService()) return;
    auto pad = runtime_->GetPadService();
    std::string error;
    if (!gamepad_) {
        touchContactActive_ = {};
        pad->SetConnected(0, false, error);
        return;
    }

    const auto pressed = [this](SDL_GamepadButton button) {
        return SDL_GetGamepadButton(gamepad_, button);
    };
    const auto axisByte = [](Sint16 value) -> uint8_t {
        const int32_t shifted = static_cast<int32_t>(value) + 32768;
        return static_cast<uint8_t>((std::max)(0, (std::min)(255,
            (shifted * 255) / 65535)));
    };
    const auto triggerByte = [](Sint16 value) -> uint8_t {
        const int32_t clamped = (std::max)(0, (std::min)(32767,
            static_cast<int32_t>(value)));
        return static_cast<uint8_t>((clamped * 255) / 32767);
    };

    Core::Pad::PadState state;
    state.connected = true;
    state.leftStickX = axisByte(SDL_GetGamepadAxis(gamepad_, SDL_GAMEPAD_AXIS_LEFTX));
    state.leftStickY = 255 - axisByte(SDL_GetGamepadAxis(gamepad_, SDL_GAMEPAD_AXIS_LEFTY));
    state.rightStickX = axisByte(SDL_GetGamepadAxis(gamepad_, SDL_GAMEPAD_AXIS_RIGHTX));
    state.rightStickY = 255 - axisByte(SDL_GetGamepadAxis(gamepad_, SDL_GAMEPAD_AXIS_RIGHTY));
    state.leftTrigger = triggerByte(SDL_GetGamepadAxis(gamepad_, SDL_GAMEPAD_AXIS_LEFT_TRIGGER));
    state.rightTrigger = triggerByte(SDL_GetGamepadAxis(gamepad_, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER));
    state.timestamp = static_cast<uint64_t>(std::chrono::duration_cast<
        std::chrono::nanoseconds>(std::chrono::steady_clock::now()
            .time_since_epoch()).count());

    auto button = [&](SDL_GamepadButton gamepadButton, uint32_t mask) {
        if (pressed(gamepadButton)) state.buttons |= mask;
    };
    button(SDL_GAMEPAD_BUTTON_SOUTH, Core::Pad::Button::Cross);
    button(SDL_GAMEPAD_BUTTON_EAST, Core::Pad::Button::Circle);
    button(SDL_GAMEPAD_BUTTON_WEST, Core::Pad::Button::Square);
    button(SDL_GAMEPAD_BUTTON_NORTH, Core::Pad::Button::Triangle);
    button(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, Core::Pad::Button::L1);
    button(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, Core::Pad::Button::R1);
    button(SDL_GAMEPAD_BUTTON_LEFT_STICK, Core::Pad::Button::L3);
    button(SDL_GAMEPAD_BUTTON_RIGHT_STICK, Core::Pad::Button::R3);
    button(SDL_GAMEPAD_BUTTON_DPAD_UP, Core::Pad::Button::Up);
    button(SDL_GAMEPAD_BUTTON_DPAD_DOWN, Core::Pad::Button::Down);
    button(SDL_GAMEPAD_BUTTON_DPAD_LEFT, Core::Pad::Button::Left);
    button(SDL_GAMEPAD_BUTTON_DPAD_RIGHT, Core::Pad::Button::Right);
    button(SDL_GAMEPAD_BUTTON_START, Core::Pad::Button::Options);
    button(SDL_GAMEPAD_BUTTON_BACK, Core::Pad::Button::Share);
    button(SDL_GAMEPAD_BUTTON_TOUCHPAD, Core::Pad::Button::TouchPad);
    if (state.leftTrigger != 0) state.buttons |= Core::Pad::Button::L2;
    if (state.rightTrigger != 0) state.buttons |= Core::Pad::Button::R2;

    const int touchpadCount = SDL_GetNumGamepadTouchpads(gamepad_);
    const int fingerCount = touchpadCount > 0
        ? SDL_GetNumGamepadTouchpadFingers(gamepad_, 0) : 0;
    for (int finger = 0; finger < 2; ++finger) {
        bool down = false;
        float x = 0.0f;
        float y = 0.0f;
        float pressure = 0.0f;
        const bool valid = finger < fingerCount &&
            SDL_GetGamepadTouchpadFinger(gamepad_, 0, finger, &down, &x, &y,
                                         &pressure);
        if (!valid || !down) {
            touchContactActive_[finger] = false;
            continue;
        }
        if (!touchContactActive_[finger]) {
            touchContactActive_[finger] = true;
            touchContactIds_[finger] = nextTouchContactId_;
            nextTouchContactId_ = nextTouchContactId_ >= 127
                ? 1 : static_cast<uint8_t>(nextTouchContactId_ + 1);
        }
        Core::Pad::PadTouchPoint& touch = state.touches[finger];
        touch.active = true;
        touch.id = touchContactIds_[finger];
        touch.x = static_cast<uint16_t>(std::lround(
            std::clamp(x, 0.0f, 1.0f) * 1919.0f));
        touch.y = static_cast<uint16_t>(std::lround(
            std::clamp(y, 0.0f, 1.0f) * 942.0f));
    }

    pad->SetControllerState(0, state, error);
}

void MainWindow::PollGamepadMenuInput() {
    constexpr int kStickThreshold = 18000;
    constexpr uint64_t kInitialDelayMs = 380;
    constexpr uint64_t kRepeatDelayMs = 140;
    if (!gamepad_ || closeRequested_ || showConsole_ ||
        ImGui::GetIO().WantTextInput) {
        stickNavDirection_ = 0;
        stickNavNextTick_ = 0;
        return;
    }

    const int x = SDL_GetGamepadAxis(gamepad_, SDL_GAMEPAD_AXIS_LEFTX);
    const int y = SDL_GetGamepadAxis(gamepad_, SDL_GAMEPAD_AXIS_LEFTY);
    const int absX = x < 0 ? -x : x;
    const int absY = y < 0 ? -y : y;
    int direction = 0;
    if (absX >= kStickThreshold || absY >= kStickThreshold) {
        if (absX >= absY) direction = x < 0 ? 1 : 2;
        else direction = y < 0 ? 3 : 4;
    }

    const uint64_t now = SDL_GetTicks();
    if (direction == 0) {
        stickNavDirection_ = 0;
        stickNavNextTick_ = 0;
        return;
    }
    if (direction == stickNavDirection_ && now < stickNavNextTick_) return;
    stickNavNextTick_ = now + (direction == stickNavDirection_
        ? kRepeatDelayMs : kInitialDelayMs);
    stickNavDirection_ = direction;

    if (screen_ == Screen::Boot || screen_ == Screen::HealthWarning) return;
    if (direction == 1 || direction == 2) {
        const int delta = direction == 1 ? -1 : 1;
        if (screen_ == Screen::Welcome) SelectProfile(delta);
        else if (overlay_ != Overlay::None) Navigate(delta);
        else if (screen_ == Screen::Settings) ChangeSettingsPage(delta);
        else Navigate(delta);
        return;
    }
    if (overlay_ != Overlay::None) {
        Navigate(direction == 3 ? -1 : 1);
    } else if (screen_ == Screen::Library) {
        Navigate(direction == 3 ? -libraryColumns_ : libraryColumns_);
    } else if (screen_ == Screen::Settings) {
        Navigate(direction == 3 ? -1 : 1);
    }
}

void MainWindow::RunLoop() {
    isRunning_ = true;
    while (isRunning_) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            ImGui_ImplSDL3_ProcessEvent(&event);
            if (!closeRequested_) {
                HandleGamepadEvent(event);
            }
            if (event.type == SDL_EVENT_QUIT) {
                RequestApplicationClose();
            }
            if (event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED &&
                event.window.windowID == SDL_GetWindowID(window_)) {
                RequestApplicationClose();
            }
            if (event.type == SDL_EVENT_AUDIO_DEVICE_REMOVED) {
                bool removed = false;
                {
                    std::lock_guard<std::mutex> lock(audioMutex_);
                    // A stream bound to the removed device must be recreated;
                    // closing here also makes the next added event retry.
                    removed = audioStream_ != nullptr;
                }
                if (removed) {
                    LOG_WARNING("GUI", "Audio device lost; closing the stream for retry.");
                    CloseAudioStream();
                }
            }
            if (event.type == SDL_EVENT_AUDIO_DEVICE_ADDED && !audioStream_) {
                OpenAudioStream();
            }
        }

        PollGamepadState();
        PumpAudio();
        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        PollGamepadMenuInput();

        const float dt = (std::min)(ImGui::GetIO().DeltaTime, 0.05f);
        RenderShell(dt);

        if (closeRequested_ && executionTask_ &&
            std::chrono::steady_clock::now() >= closeDeadline_) {
            LOG_WARNING("GUI",
                "Guest did not stop within the shutdown deadline; detaching the worker.");
            executionTask_->RequestStop();
            executionTask_->Detach();
            executionTask_.reset();
            shutdownBlocked_ = false;
            isRunning_ = false;
        }

        ImGui::Render();
        SDL_SetRenderDrawColor(renderer_, 3, 5, 10, 255);
        SDL_RenderClear(renderer_);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer_);
        SDL_RenderPresent(renderer_);
    }
}

void MainWindow::Shutdown() {
    if (shutdown_) return;
    shutdown_ = true;
    isRunning_ = false;

    if (executionTask_ && !executionTask_->IsFinished()) {
        executionTask_->RequestStop();
        if (executionTask_->WaitFor(std::chrono::milliseconds(1500))) {
            executionTask_->Join();
        } else {
            const auto result = executionTask_->SnapshotResult();
            LOG_WARNING("GUI", std::string("Guest did not stop before application shutdown: ") +
                result.diagnostic);
            // The worker owns a shared runtime reference. Detaching this handle
            // keeps guest memory and services alive until native execution ends.
            executionTask_->Detach();
        }
    }
    executionTask_.reset();
    if (runtime_ && runtime_->GetAudioOutService())
        runtime_->GetAudioOutService()->SetSink({});
    if (runtime_ && runtime_->GetPadService()) {
        runtime_->GetPadService()->SetVibrationSink({});
        runtime_->GetPadService()->SetLightBarSink({});
    }
    CloseAudioStream();
    runtime_.reset();
    CloseGamepad();
    ClearArtTextures();

    if (frameTexture_) {
        SDL_DestroyTexture(frameTexture_);
        frameTexture_ = nullptr;
    }
    if (imguiInitialized_) {
        ImGui_ImplSDLRenderer3_Shutdown();
        ImGui_ImplSDL3_Shutdown();
        ImGui::DestroyContext();
        imguiInitialized_ = false;
    }
    if (renderer_) {
        SDL_DestroyRenderer(renderer_);
        renderer_ = nullptr;
    }
    if (window_) {
        SDL_DestroyWindow(window_);
        window_ = nullptr;
    }
    if (sdlInitialized_) {
        SDL_Quit();
        sdlInitialized_ = false;
    }
}

// ---------------------------------------------------------------------------
// Frame shell
// ---------------------------------------------------------------------------

void MainWindow::RenderShell(float dt) {
    ImGuiIO& io = ImGui::GetIO();
    const ImVec2 display = io.DisplaySize;
    const float s = UiScale();

    uiTime_ += dt;
    screenTime_ += dt;

    overlayAnim_ += ((overlay_ == Overlay::None ? 0.0f : 1.0f) - overlayAnim_) *
        (std::min)(1.0f, dt * 14.0f);

    if (focusedItem_ < 0) focusedItem_ = 0;
    if (focusedItem_ >= CarouselItemCount()) focusedItem_ = CarouselItemCount() - 1;
    tileFocus_.resize(static_cast<size_t>(CarouselItemCount()), 0.0f);
    for (int i = 0; i < CarouselItemCount(); ++i) {
        const float target = (i == focusedItem_) ? 1.0f : 0.0f;
        float& value = tileFocus_[static_cast<size_t>(i)];
        value += (target - value) * (std::min)(1.0f, dt * 13.0f);
    }

    const float tileStep = (kCarouselTile + kCarouselGap) * s;
    const float targetScroll = static_cast<float>(focusedItem_) * tileStep;
    carouselScroll_ += (targetScroll - carouselScroll_) * (std::min)(1.0f, dt * 11.0f);

    ImVec4 targetTint = profiles_[static_cast<size_t>(activeProfile_)].accent;
    if (const GameEntry* game = FocusedGame()) {
        targetTint = Ps5::AccentFor(game->titleId.empty() ? game->title : game->titleId);
    } else if (IsRuntimeActive()) {
        targetTint = Ps5::AccentFor(activeGameTitle_);
    }
    ambientTint_ = Ps5::Mix(ambientTint_, targetTint, (std::min)(1.0f, dt * 2.4f));

    ConsumePendingLaunch();
    ConsumePendingFolder();
    PollRuntimeTask();
    UpdateFrameTexture();

    HandleInput();
    const bool blocked = overlay_ != Overlay::None || showConsole_ || closeRequested_;
    uiInteractive_ = !blocked;

    if (display.x < 1.0f || display.y < 1.0f) return;

    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(display);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::Begin("LayraConsoleShell", nullptr,
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar |
        ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoNavFocus |
        ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoBackground |
        ImGuiWindowFlags_NoSavedSettings);
    ImDrawList* dl = ImGui::GetWindowDrawList();

    const bool interactive = !blocked;
    switch (screen_) {
        case Screen::Boot:          RenderBoot(dl); break;
        case Screen::HealthWarning: RenderHealthWarning(dl); break;
        case Screen::Welcome:       RenderWelcome(dl, interactive); break;
        case Screen::Home:          RenderHome(dl, interactive); break;
        case Screen::Library:       RenderLibrary(dl, interactive); break;
        case Screen::Settings:      RenderSettings(dl, interactive); break;
        case Screen::Game:          RenderGame(dl); break;
    }

    if (screen_ != Screen::Boot) {
        const float fade = 1.0f - SmoothStep(0.0f, 0.32f, screenTime_);
        if (fade > 0.001f) {
            dl->AddRectFilled(ImVec2(0.0f, 0.0f), display,
                IM_COL32(0, 0, 0, static_cast<int>(fade * 225.0f)));
        }
    }

    if (showConsole_) {
        uiInteractive_ = true;
        RenderConsole(dl);
    }
    if (overlay_ != Overlay::None) {
        uiInteractive_ = !closeRequested_;
        RenderOverlays(dl);
    }
    RenderToast(dl);
    if (closeRequested_) {
        RenderShutdown(dl);
    }

    ImGui::End();
    ImGui::PopStyleVar();
}

void MainWindow::RenderBoot(ImDrawList* dl) {
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float s = UiScale();
    const float t = screenTime_;

    if (t > 3.9f) {
        SetScreen(Screen::HealthWarning);
        return;
    }

    dl->AddRectFilled(ImVec2(0.0f, 0.0f), display, IM_COL32(0, 0, 0, 255));

    const ImVec2 center(display.x * 0.5f, display.y * 0.43f);
    const float appear = SmoothStep(0.10f, 1.0f, t);
    const float fadeOut = 1.0f - SmoothStep(3.10f, 3.85f, t);
    const float alpha = appear * fadeOut;

    for (int i = 0; i < 44; ++i) {
        const float step = static_cast<float>(i) / 43.0f;
        const float radius = display.y * 0.55f * (1.0f - step) + 20.0f * s;
        dl->AddCircleFilled(center, radius,
            Ps5::ToColor(ImVec4(0.02f, 0.22f, 0.55f, 1.0f), 0.0025f + step * 0.0025f), 56);
    }

    // Rising light motes. Independent seeds for X and Y keep the field random
    // instead of collapsing into a diagonal trail.
    for (int i = 0; i < 90; ++i) {
        const float seedX = std::fmod(static_cast<float>(i) * 0.754877666f + 0.13f, 1.0f);
        const float seedY = std::fmod(static_cast<float>(i) * 0.569840291f + 0.71f, 1.0f);
        const float x = std::fmod(seedX * 1877.0f + t * (4.0f + seedX * 14.0f),
                                  display.x + 100.0f) - 50.0f;
        const float y = display.y + 30.0f -
            std::fmod(seedY * 733.0f + t * (9.0f + seedY * 20.0f), display.y + 80.0f);
        dl->AddCircleFilled(ImVec2(x, y), (0.7f + seedY * 1.5f) * s,
            IM_COL32(120, 190, 255, static_cast<int>(26.0f * alpha + seedY * 40.0f * alpha)), 6);
    }

    // Four companion glyphs orbiting the mark.
    const float orbit = 112.0f * s;
    const float orbitRadius = 19.0f * s;
    for (int i = 0; i < 4; ++i) {
        const float angle = static_cast<float>(i) * 1.5707963f + t * 0.16f;
        const ImVec2 glyph(center.x + std::cos(angle) * orbit, center.y + std::sin(angle) * orbit);
        Ps5::ShapeGlyph(dl, glyph, orbitRadius,
            i, IM_COL32(120, 185, 255, static_cast<int>(70.0f * alpha)), 1.4f * s);
    }

    const float logoPulse = 1.0f + 0.02f * std::sin(t * 3.0f);
    const float logoSize = 92.0f * s * logoPulse;
    const ImVec2 logoMin(center.x - logoSize * 0.5f, center.y - logoSize * 0.5f);
    const ImVec2 logoMax(center.x + logoSize * 0.5f, center.y + logoSize * 0.5f);
    for (int i = 8; i >= 1; --i) {
        Ps5::RoundRectOutline(dl,
            ImVec2(logoMin.x - i * 2.0f * s, logoMin.y - i * 2.0f * s),
            ImVec2(logoMax.x + i * 2.0f * s, logoMax.y + i * 2.0f * s),
            24.0f * s, IM_COL32(40, 140, 255, static_cast<int>(alpha * 10.0f)), 1.0f);
    }
    Ps5::RoundRect(dl, logoMin, logoMax, 24.0f * s,
        IM_COL32(0, 72, 168, static_cast<int>(255.0f * alpha)));
    Ps5::RoundRect(dl, ImVec2(logoMin.x, logoMin.y),
        ImVec2(logoMax.x, logoMin.y + logoSize * 0.52f), 24.0f * s,
        IM_COL32(58, 150, 255, static_cast<int>(110.0f * alpha)));
    Ps5::RoundRectOutline(dl, logoMin, logoMax, 24.0f * s,
        IM_COL32(160, 210, 255, static_cast<int>(90.0f * alpha)), 1.2f * s);

    // A light "L" drawn with rounded strokes.
    const float stroke = 8.5f * s;
    const ImU32 markColor = IM_COL32(255, 255, 255, static_cast<int>(245.0f * alpha));
    dl->AddLine(ImVec2(center.x - 18.0f * s, center.y - 24.0f * s),
                ImVec2(center.x - 18.0f * s, center.y + 22.0f * s), markColor, stroke);
    dl->AddLine(ImVec2(center.x - 18.0f * s, center.y + 22.0f * s),
                ImVec2(center.x + 24.0f * s, center.y + 22.0f * s), markColor, stroke);
    dl->AddCircleFilled(ImVec2(center.x - 18.0f * s, center.y + 22.0f * s),
        stroke * 0.5f, markColor, 12);

    const float barWidth = 210.0f * s * EaseOutCubic(SmoothStep(0.15f, 1.4f, t));
    const float barY = center.y + 78.0f * s;
    for (int i = 5; i >= 1; --i) {
        dl->AddLine(ImVec2(center.x - barWidth * 0.5f, barY),
                    ImVec2(center.x + barWidth * 0.5f, barY),
                    IM_COL32(60, 160, 255, static_cast<int>(alpha * 8.0f)), i * 2.2f * s);
    }
    dl->AddLine(ImVec2(center.x - barWidth * 0.5f, barY),
                ImVec2(center.x + barWidth * 0.5f, barY),
                IM_COL32(150, 205, 255, static_cast<int>(alpha * 190.0f)), 1.6f * s);

    const float wordSize = 45.0f * s;
    const float tracking = 7.0f * s;
    const float wordWidth = Ps5::TrackedWidth(fonts_.light, wordSize, "LAYRA", tracking);
    const float psWidth = Ps5::TrackedWidth(fonts_.semibold, wordSize, "PS5", tracking * 0.6f);
    const float gap = 14.0f * s;
    const float wordX = center.x - (wordWidth + gap + psWidth) * 0.5f;
    const float wordY = center.y + 132.0f * s;
    Ps5::TextTracked(dl, fonts_.light, wordSize, ImVec2(wordX, wordY),
        IM_COL32(245, 249, 255, static_cast<int>(245.0f * alpha)), "LAYRA", tracking);
    Ps5::TextTracked(dl, fonts_.semibold, wordSize, ImVec2(wordX + wordWidth + gap, wordY),
        IM_COL32(90, 175, 255, static_cast<int>(250.0f * alpha)), "PS5", tracking * 0.6f);

    Ps5::TextCenteredX(dl, fonts_.regular, 9.5f * s, center.x, wordY + 62.0f * s,
        IM_COL32(150, 170, 195, static_cast<int>(150.0f * alpha)),
        "PLAYSTATION 5 EMULATION");

    // Progress hairline.
    const float progressY = display.y - 54.0f * s;
    const float progressWidth = 190.0f * s;
    Ps5::RoundRect(dl, ImVec2(center.x - progressWidth * 0.5f, progressY),
        ImVec2(center.x + progressWidth * 0.5f, progressY + 2.0f * s), 1.0f * s,
        IM_COL32(255, 255, 255, static_cast<int>(18.0f * alpha)));
    const float progress = Clamp01(t / 3.0f);
    if (progress > 0.0f) {
        Ps5::RoundRect(dl, ImVec2(center.x - progressWidth * 0.5f, progressY),
            ImVec2(center.x - progressWidth * 0.5f + progressWidth * progress, progressY + 2.0f * s),
            1.0f * s, IM_COL32(70, 165, 255, static_cast<int>(220.0f * alpha)));
    }

    Ps5::Text(dl, fonts_.regular, 9.0f * s, ImVec2(32.0f * s, display.y - 32.0f * s),
        IM_COL32(110, 125, 145, static_cast<int>(180.0f * alpha)),
        std::string("System software ") + kVersion);
    Ps5::TextRight(dl, fonts_.regular, 10.0f * s, display.x - 32.0f * s,
        display.y - 33.0f * s, IM_COL32(160, 175, 195, static_cast<int>(190.0f * alpha)),
        "Press Enter to continue");
}

void MainWindow::RenderHealthWarning(ImDrawList* dl) {
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float s = UiScale();

    if (screenTime_ > 24.0f) {
        SetScreen(Screen::Welcome);
        return;
    }

    dl->AddRectFilled(ImVec2(0.0f, 0.0f), display, IM_COL32(1, 2, 5, 255));
    for (int i = 0; i < 30; ++i) {
        const float step = static_cast<float>(i) / 29.0f;
        dl->AddCircleFilled(ImVec2(display.x * 0.5f, display.y * 1.04f),
            display.y * 0.55f * (1.0f - step) + 30.0f * s,
            IM_COL32(25, 80, 160, static_cast<int>(2.0f + step * 2.0f)), 48);
    }

    const float x = display.x * 0.095f;
    const float contentWidth = (std::min)(display.x * 0.68f, 780.0f * s);
    Ps5::TextTracked(dl, fonts_.semibold, 9.0f * s, ImVec2(x, 54.0f * s),
        IM_COL32(150, 165, 185, 210), "LAYRA PS5", 2.2f * s);
    Ps5::TextRight(dl, fonts_.regular, 9.0f * s, display.x - x, 54.0f * s,
        IM_COL32(110, 122, 140, 190), std::string("System software ") + kVersion);

    float y = 108.0f * s;
    Ps5::Text(dl, fonts_.light, 27.0f * s, ImVec2(x, y), Ps5::Theme::Text,
        "Important Health Warning About Playing Video Games");
    y += 40.0f * s;
    dl->AddLine(ImVec2(x, y), ImVec2(x + 54.0f * s, y),
        IM_COL32(60, 140, 240, 220), 2.0f * s);
    y += 10.0f * s;

    auto section = [&](const char* heading, const char* body) {
        y += 22.0f * s;
        Ps5::Text(dl, fonts_.semibold, 13.5f * s, ImVec2(x, y), Ps5::Theme::Text, heading);
        y += 21.0f * s;
        for (const std::string& line : Ps5::Wrap(fonts_.regular, 12.5f * s, body, contentWidth)) {
            Ps5::Text(dl, fonts_.regular, 12.5f * s, ImVec2(x, y),
                IM_COL32(160, 172, 190, 235), line);
            y += 18.0f * s;
        }
        y += 8.0f * s;
    };

    section("Photosensitive seizures",
        "A very small percentage of people may experience a seizure when exposed to certain "
        "visual images, including flashing lights or patterns that may appear in video games. "
        "Consult a doctor before playing if you or anyone in your family has a history of "
        "seizures or epilepsy.");
    section("Take breaks",
        "Play in a well-lit room, sit a safe distance from the screen, and take a 15-minute "
        "break every hour. Stop and consult a doctor if you experience dizziness, nausea, "
        "fatigue, or discomfort while playing.");
    section("Comfort and safety",
        "Avoid prolonged use of the controller and headset. Keep the console and accessories "
        "away from moisture, heat, and direct sunlight. This emulator is a development build; "
        "pause and save regularly.");

    const ImVec2 okPos(display.x - x - 128.0f * s, display.y - 104.0f * s);
    if (PillButton("##health_ok", okPos, ImVec2(128.0f * s, 42.0f * s), "OK", true)) {
        SetScreen(Screen::Welcome);
    }

    const float hintY = display.y - 56.0f * s;
    Ps5::ShapeGlyph(dl, ImVec2(x + 6.0f * s, hintY + 6.0f * s), 11.0f * s, 0,
        IM_COL32(150, 163, 182, 220), 1.3f * s);
    Ps5::Text(dl, fonts_.regular, 10.5f * s, ImVec2(x + 22.0f * s, hintY),
        IM_COL32(150, 163, 182, 220), "Press Enter or Cross to continue");

    // Countdown hairline: the notice advances on its own if left alone.
    const float remaining = 1.0f - Clamp01(screenTime_ / 24.0f);
    dl->AddRectFilled(ImVec2(0.0f, display.y - 2.0f * s),
        ImVec2(display.x * remaining, display.y), IM_COL32(45, 120, 220, 150));
}

void MainWindow::RenderWelcome(ImDrawList* dl, bool interactive) {
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float s = UiScale();
    welcomeProfile_ = std::clamp(welcomeProfile_, 0, static_cast<int>(profiles_.size()) - 1);
    const Profile& selected = profiles_[static_cast<size_t>(welcomeProfile_)];

    Ps5::Ambient(dl, display, s, selected.accent, uiTime_);
    const float appear = SmoothStep(0.0f, 0.5f, screenTime_);

    Ps5::TextCenteredX(dl, fonts_.light, 26.0f * s, display.x * 0.5f,
        display.y * 0.205f, IM_COL32(245, 249, 255, static_cast<int>(appear * 255.0f)),
        "Who's using this console?");
    Ps5::TextCenteredX(dl, fonts_.regular, 11.0f * s, display.x * 0.5f,
        display.y * 0.205f + 38.0f * s,
        IM_COL32(150, 163, 182, static_cast<int>(appear * 220.0f)),
        "Choose a profile to sign in");

    const float rowY = display.y * 0.47f;
    const float spacing = 190.0f * s;
    const float centerIndex = (static_cast<float>(profiles_.size()) - 1.0f) * 0.5f;
    bool signIn = false;
    for (int i = 0; i < static_cast<int>(profiles_.size()); ++i) {
        const bool isSelected = i == welcomeProfile_;
        const float radius = (isSelected ? 48.0f : 38.0f) * s;
        const ImVec2 center(display.x * 0.5f +
            (static_cast<float>(i) - centerIndex) * spacing, rowY);
        const ImVec2 hitMin(center.x - radius - 8.0f * s, center.y - radius - 8.0f * s);
        const ImVec2 hitMax(center.x + radius + 8.0f * s, center.y + radius + 8.0f * s);
        bool hovered = false;
        bool clicked = false;
        if (interactive) {
            ImGui::SetCursorScreenPos(hitMin);
            const std::string id = "##profile_" + std::to_string(i);
            clicked = ImGui::InvisibleButton(id.c_str(),
                ImVec2(hitMax.x - hitMin.x, hitMax.y - hitMin.y));
            hovered = ImGui::IsItemHovered();
            if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        }

        const ImU32 accent = Ps5::ToColor(profiles_[static_cast<size_t>(i)].accent, 1.0f);
        if (isSelected) {
            for (int layer = 7; layer >= 1; --layer) {
                dl->AddCircleFilled(center, radius + static_cast<float>(layer) * 3.0f * s,
                    Ps5::WithAlpha(accent, 0.012f * appear), 56);
            }
        }
        const ImU32 base = IM_COL32(24, 31, 46, static_cast<int>(appear * 255.0f));
        const ImU32 fill = Ps5::Mix(base, accent, isSelected ? 0.46f : 0.28f);
        dl->AddCircleFilled(center, radius, fill, 48);
        dl->AddCircleFilled(ImVec2(center.x, center.y - radius * 0.18f), radius * 0.78f,
            Ps5::Mix(fill, IM_COL32(255, 255, 255, 255), hovered ? 0.10f : 0.04f), 48);
        Ps5::IconUser(dl, center, radius * 0.92f,
            IM_COL32(246, 250, 255, static_cast<int>(appear * 245.0f)),
            (isSelected ? 2.2f : 1.8f) * s);
        dl->AddCircle(center, radius,
            isSelected ? IM_COL32(255, 255, 255, static_cast<int>(appear * 235.0f))
                       : IM_COL32(255, 255, 255, static_cast<int>(appear * 60.0f)),
            48, isSelected ? 2.4f * s : 1.0f);
        if (isSelected) {
            dl->AddCircle(center, radius + 7.0f * s, Ps5::WithAlpha(accent, 0.42f * appear),
                48, 1.5f * s);
        }

        Ps5::TextCenteredX(dl, isSelected ? fonts_.semibold : fonts_.regular,
            (isSelected ? 13.0f : 11.5f) * s, center.x, rowY + radius + 18.0f * s,
            isSelected ? IM_COL32(245, 249, 255, static_cast<int>(appear * 255.0f))
                       : IM_COL32(165, 176, 194, static_cast<int>(appear * 230.0f)),
            profiles_[static_cast<size_t>(i)].name);
        if (clicked) {
            if (isSelected) {
                signIn = true;
            } else {
                welcomeProfile_ = i;
                SaveProfileState();
            }
        }
    }

    const Profile& current = profiles_[static_cast<size_t>(welcomeProfile_)];
    const ImVec2 selectedCenter(display.x * 0.5f +
        (static_cast<float>(welcomeProfile_) - centerIndex) * spacing, rowY);
    Ps5::TextCenteredX(dl, fonts_.regular, 10.5f * s, selectedCenter.x,
        rowY + 90.0f * s, IM_COL32(145, 158, 178, static_cast<int>(appear * 220.0f)),
        current.tag);
    dl->AddLine(ImVec2(selectedCenter.x - 24.0f * s, rowY + 112.0f * s),
                ImVec2(selectedCenter.x + 24.0f * s, rowY + 112.0f * s),
                Ps5::WithAlpha(Ps5::ToColor(current.accent, 1.0f), 0.75f * appear),
                2.0f * s);

    Ps5::TextCenteredX(dl, fonts_.regular, 9.5f * s, display.x * 0.5f,
        display.y - 46.0f * s,
        IM_COL32(120, 134, 154, static_cast<int>(appear * 190.0f)),
        interactive
            ? "Press Enter or Cross to sign in   •   Left / Right to switch user"
            : "Press Enter or Cross to sign in");

    if (signIn) Confirm();
}

// ---------------------------------------------------------------------------
// Home
// ---------------------------------------------------------------------------

void MainWindow::RenderHome(ImDrawList* dl, bool interactive) {
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float s = UiScale();

    Ps5::Ambient(dl, display, s, ambientTint_, uiTime_);
    RenderHeroBackdrop(dl);
    RenderCarousel(dl, interactive);
    RenderTopBar(dl, interactive);
    RenderHero(dl, interactive);
    RenderHints(dl);
    if (IsRuntimeActive()) {
        RenderRunningPill(dl, interactive);
    }
}

void MainWindow::RenderHeroBackdrop(ImDrawList* dl) {
    const GameEntry* game = FocusedGame();
    if (!game || game->heroPath.empty()) return;
    SDL_Texture* texture = ArtTextureFor(game->heroPath);
    if (!texture) return;

    float width = 0.0f;
    float height = 0.0f;
    if (!SDL_GetTextureSize(texture, &width, &height) || width <= 0.0f || height <= 0.0f) return;
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    if (display.x <= 0.0f || display.y <= 0.0f) return;

    // Crop to cover instead of stretching: keep the centre of the key art.
    const float screenAspect = display.x / display.y;
    const float imageAspect = width / height;
    ImVec2 uv0(0.0f, 0.0f);
    ImVec2 uv1(1.0f, 1.0f);
    if (imageAspect > screenAspect) {
        const float visible = screenAspect / imageAspect;
        uv0.x = (1.0f - visible) * 0.5f;
        uv1.x = 1.0f - uv0.x;
    } else {
        const float visible = imageAspect / screenAspect;
        uv0.y = (1.0f - visible) * 0.5f;
        uv1.y = 1.0f - uv0.y;
    }

    dl->AddImage(TextureId(texture), ImVec2(0.0f, 0.0f), display, uv0, uv1,
        IM_COL32(255, 255, 255, 255));
    dl->AddRectFilled(ImVec2(0.0f, 0.0f), display, IM_COL32(3, 6, 12, 96));
    const ImU32 clear = IM_COL32(0, 0, 0, 0);
    const ImU32 edge = IM_COL32(3, 6, 12, 255);
    dl->AddRectFilledMultiColor(ImVec2(0.0f, 0.0f), ImVec2(display.x, display.y * 0.20f),
        edge, edge, clear, clear);
    dl->AddRectFilledMultiColor(ImVec2(0.0f, 0.0f), ImVec2(display.x * 0.78f, display.y),
        edge, clear, clear, edge);
    dl->AddRectFilledMultiColor(ImVec2(0.0f, display.y * 0.58f), display,
        clear, clear, edge, edge);
}

void MainWindow::RenderCarousel(ImDrawList* dl, bool interactive) {
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float s = UiScale();
    const float base = kCarouselTile * s;
    const float gap = kCarouselGap * s;
    const float centerY = display.y * 0.63f;
    // A console home anchors the selected tile just right of the hero and lets
    // the row continue off the right edge, rather than centring the tile.
    const float anchorX = display.x * 0.30f;
    const int count = CarouselItemCount();
    bool activate = false;

    for (int i = 0; i < count; ++i) {
        const float centerX = anchorX + static_cast<float>(i) * (base + gap) - carouselScroll_;
        if (centerX < -base * 0.75f || centerX > display.x + base * 0.75f) continue;
        const bool hovered = interactive && ImGui::IsMouseHoveringRect(
            ImVec2(centerX - base * 0.5f, centerY - base * 0.5f),
            ImVec2(centerX + base * 0.5f, centerY + base * 0.5f));
        if (!hovered) continue;
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        const bool wasFocused = focusedItem_ == i;
        focusedItem_ = i;
        if (ImGui::IsMouseClicked(0) && wasFocused) {
            activate = true;
        }
    }

    for (float focusPass = 0.0f; focusPass < 2.0f; focusPass += 1.0f) {
        for (int i = 0; i < count; ++i) {
            const bool isFocused = (i == focusedItem_);
            if ((focusPass < 0.5f) == isFocused) continue;
            const float centerX = anchorX + static_cast<float>(i) * (base + gap) - carouselScroll_;
            if (centerX < -base || centerX > display.x + base) continue;

            const float focus = tileFocus_.empty() ? (isFocused ? 1.0f : 0.0f)
                                                   : tileFocus_[static_cast<size_t>(i)];
            const float scale = 0.92f + 0.10f * focus;
            const float size = base * scale;
            const ImVec2 min(centerX - size * 0.5f, centerY - size * 0.5f);
            const ImVec2 max(centerX + size * 0.5f, centerY + size * 0.5f);
            // Suppress the white selection outline while a modal or the
            // developer console covers the home screen; otherwise it ghosts
            // through the dim layer as a bright rounded rectangle.
            const float borderFocus = interactive
                ? (isFocused ? 1.0f : focus * 0.5f)
                : 0.0f;

            if (i < static_cast<int>(games_.size())) {
                const GameEntry& game = games_[static_cast<size_t>(i)];
                const ImVec4 accent = Ps5::AccentFor(game.titleId.empty() ? game.title : game.titleId);
                SDL_Texture* artwork = ArtTextureFor(game.coverPath);
                Ps5::Cover(dl, min, max, 16.0f * s, game.title, game.titleId, accent,
                    borderFocus, i, artwork ? TextureId(artwork) : static_cast<ImTextureID>(0));
            } else {
                Ps5::RoundRect(dl, min, max, 16.0f * s, IM_COL32(9, 13, 22, 255));
                for (int ring = 0; ring < 12; ++ring) {
                    const float step = static_cast<float>(ring) / 11.0f;
                    dl->AddCircleFilled(ImVec2(centerX, centerY - size * 0.08f),
                        size * 0.34f * (1.0f - step) + size * 0.02f,
                        Ps5::ToColor(ambientTint_, 0.02f + step * 0.018f), 40);
                }
                Ps5::IconLibrary(dl, ImVec2(centerX, centerY - size * 0.12f), 48.0f * s,
                    IM_COL32(235, 241, 250, static_cast<int>(190.0f + 60.0f * borderFocus)),
                    1.6f * s);
                Ps5::TextCenteredX(dl, fonts_.semibold, 13.0f * s, centerX,
                    centerY + size * 0.16f, Ps5::Theme::Text, "Game Library");
                Ps5::TextCenteredX(dl, fonts_.regular, 9.5f * s, centerX,
                    centerY + size * 0.26f, IM_COL32(150, 162, 182, 210),
                    TitleCount(games_.size()));
                if (borderFocus > 0.01f) {
                    Ps5::Glow(dl, min, max, 16.0f * s, IM_COL32(255, 255, 255, 255),
                        3, 7.0f * borderFocus);
                    Ps5::RoundRectOutline(dl, min, max, 16.0f * s,
                        IM_COL32(255, 255, 255, static_cast<int>(90.0f + 165.0f * borderFocus)),
                        2.0f);
                } else {
                    Ps5::RoundRectOutline(dl, min, max, 16.0f * s, Ps5::Theme::Border, 1.0f);
                }
            }
        }
    }

    if (activate) {
        ActivateFocused();
    }
}

void MainWindow::RenderHero(ImDrawList* dl, bool interactive) {
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float s = UiScale();
    const GameEntry* game = FocusedGame();
    const bool library = (focusedItem_ >= static_cast<int>(games_.size()));

    const float x = 84.0f * s;
    float y = 104.0f * s;

    if (games_.empty()) {
        Ps5::TextTracked(dl, fonts_.semibold, 9.0f * s, ImVec2(x, y),
            IM_COL32(80, 160, 255, 235), "PS5", 2.4f * s);
        y += 20.0f * s;
        Ps5::Text(dl, fonts_.light, 36.0f * s, ImVec2(x, y), Ps5::Theme::Text,
            "Your library is empty");
        y += 46.0f * s;
        Ps5::Text(dl, fonts_.regular, 11.5f * s, ImVec2(x, y),
            IM_COL32(155, 167, 185, 235),
            "Point Layra at an extracted PS5 title and it will appear here.");
        y += 28.0f * s;
        if (PillButton("##hero_scan", ImVec2(x, y), ImVec2(184.0f * s, 42.0f * s),
                "Scan for games", true, interactive, false)) {
            SetScreen(Screen::Library);
        }
        return;
    }

    std::string title;
    std::string meta;
    bool playingThis = false;
    if (library || !game) {
        title = "Game Library";
        meta = "Everything installed on this console, in one place.";
    } else {
        title = game->title.empty() ? game->titleId : game->title;
        playingThis = IsRuntimeActive() && activeGamePath_ == game->ebootPath;
        if (!game->titleId.empty()) meta = game->titleId;
        if (!game->version.empty()) {
            if (!meta.empty()) meta += "  •  ";
            meta += "Version " + game->version;
        }
        if (meta.empty()) meta = "PlayStation 5 application";
    }

    Ps5::TextTracked(dl, fonts_.semibold, 9.0f * s, ImVec2(x, y),
        IM_COL32(80, 160, 255, 235), "PS5", 2.4f * s);
    y += 19.0f * s;
    Ps5::Text(dl, fonts_.light, 36.0f * s, ImVec2(x, y), Ps5::Theme::Text,
        Ps5::Ellipsize(fonts_.light, 36.0f * s, title, display.x * 0.62f));
    y += 46.0f * s;
    Ps5::Text(dl, fonts_.regular, 11.0f * s, ImVec2(x, y),
        IM_COL32(155, 167, 185, 235),
        Ps5::Ellipsize(fonts_.regular, 11.0f * s, meta, display.x * 0.62f));
    y += 26.0f * s;

    const std::string playLabel = (library || !game) ? "Open" : (playingThis ? "Resume" : "Play");
    if (PillButton("##hero_play", ImVec2(x, y), ImVec2(146.0f * s, 43.0f * s),
            playLabel, true, interactive, true)) {
        ActivateFocused();
    }

    // The library tile has no per-game options; only draw the control for a
    // real title. Under an overlay it stays visible but dimmed instead of
    // vanishing, which keeps the hero from shifting.
    if (game && !library) {
        const ImVec2 optionsMin(x + 156.0f * s, y);
        const ImVec2 optionsSize(52.0f * s, 43.0f * s);
        bool clicked = false;
        bool hovered = false;
        if (interactive) {
            ImGui::SetCursorScreenPos(optionsMin);
            clicked = ImGui::InvisibleButton("##hero_options", optionsSize);
            hovered = ImGui::IsItemHovered();
        }
        Ps5::RoundRect(dl, optionsMin, ImVec2(optionsMin.x + optionsSize.x, optionsMin.y + optionsSize.y),
            21.5f * s, !interactive ? IM_COL32(20, 26, 38, 190)
                : hovered ? IM_COL32(43, 54, 73, 235) : IM_COL32(24, 31, 44, 220));
        Ps5::RoundRectOutline(dl, optionsMin,
            ImVec2(optionsMin.x + optionsSize.x, optionsMin.y + optionsSize.y),
            21.5f * s, IM_COL32(255, 255, 255, interactive ? 26 : 14), 1.0f);
        Ps5::IconDots(dl, ImVec2(optionsMin.x + optionsSize.x * 0.5f, optionsMin.y + optionsSize.y * 0.5f),
            18.0f * s, !interactive ? IM_COL32(110, 122, 140, 190)
                : hovered ? Ps5::Theme::Text : Ps5::Theme::TextMuted);
        if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (clicked) {
            optionsGameIndex_ = focusedItem_;
            optionsAnchorMin_ = optionsMin;
            optionsAnchorMax_ = ImVec2(optionsMin.x + optionsSize.x, optionsMin.y + optionsSize.y);
            OpenOverlay(Overlay::GameOptions);
        }
    }
}

void MainWindow::RenderTopBar(ImDrawList* dl, bool interactive) {
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float s = UiScale();
    const float pad = 40.0f * s;
    const float centerY = 38.0f * s;
    const float avatarRadius = 18.0f * s;

    const ImVec2 avatarCenter(pad + avatarRadius, centerY);
    bool avatarClicked = false;
    bool avatarHovered = false;
    if (interactive) {
        ImGui::SetCursorScreenPos(ImVec2(avatarCenter.x - avatarRadius, avatarCenter.y - avatarRadius));
        avatarClicked = ImGui::InvisibleButton("##profile", ImVec2(avatarRadius * 2.0f, avatarRadius * 2.0f));
        avatarHovered = ImGui::IsItemHovered();
        if (avatarHovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    }
    const Profile& profile = profiles_[static_cast<size_t>(activeProfile_)];
    const ImU32 profileAccent = Ps5::ToColor(profile.accent, 1.0f);
    const ImU32 avatarBase = Ps5::Mix(IM_COL32(30, 42, 64, 255), profileAccent, 0.62f);
    dl->AddCircleFilled(avatarCenter, avatarRadius,
        avatarHovered ? Ps5::Mix(avatarBase, IM_COL32(255, 255, 255, 255), 0.12f)
                      : avatarBase, 32);
    dl->AddCircleFilled(ImVec2(avatarCenter.x, avatarCenter.y - 4.0f * s), avatarRadius * 0.88f,
        Ps5::Mix(avatarBase, IM_COL32(255, 255, 255, 255), 0.10f), 32);
    Ps5::IconUser(dl, avatarCenter, avatarRadius * 0.90f, IM_COL32(246, 250, 255, 245),
        1.8f * s);
    dl->AddCircle(avatarCenter, avatarRadius, Ps5::WithAlpha(profileAccent, 0.70f), 32, 1.5f);
    dl->AddCircleFilled(ImVec2(avatarCenter.x + avatarRadius * 0.72f,
        avatarCenter.y + avatarRadius * 0.70f), 3.4f * s, IM_COL32(78, 220, 140, 255), 10);

    Ps5::Text(dl, fonts_.semibold, 13.0f * s, ImVec2(pad + avatarRadius * 2.0f + 12.0f * s,
        centerY - 15.0f * s), Ps5::Theme::Text, profile.name);
    Ps5::Text(dl, fonts_.regular, 9.0f * s, ImVec2(pad + avatarRadius * 2.0f + 12.0f * s,
        centerY + 3.0f * s), IM_COL32(135, 148, 168, 210), profile.tag);

    if (avatarClicked) {
        OpenControlCenter();
    }

    const float iconRadius = 19.0f * s;
    const float powerX = display.x - pad - iconRadius;
    const float gearX = powerX - 46.0f * s;
    const float bellX = gearX - 46.0f * s;
    const float searchX = bellX - 46.0f * s;

    if (IconButton("##top_power", ImVec2(powerX, centerY), iconRadius,
            Ps5::Theme::TextMuted, Ps5::IconPower, interactive)) {
        OpenOverlay(Overlay::PowerMenu);
    }
    if (IconButton("##top_settings", ImVec2(gearX, centerY), iconRadius,
            Ps5::Theme::TextMuted, Ps5::IconGear, interactive)) {
        SetScreen(Screen::Settings);
    }
    if (IconButton("##top_notifications", ImVec2(bellX, centerY), iconRadius,
            Ps5::Theme::TextMuted, Ps5::IconBell, interactive)) {
        OpenOverlay(Overlay::Notifications);
    }
    if (IconButton("##top_search", ImVec2(searchX, centerY), iconRadius,
            Ps5::Theme::TextMuted, Ps5::IconSearch, interactive)) {
        focusLibrarySearch_ = true;
        SetScreen(Screen::Library);
    }

    Ps5::TextRight(dl, fonts_.regular, 12.0f * s, searchX - iconRadius - 22.0f * s,
        centerY - 8.0f * s, IM_COL32(176, 186, 204, 235), LocalClock());
}

void MainWindow::RenderHints(ImDrawList* dl) {
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float s = UiScale();
    const float y = display.y - 34.0f * s;

    float x = 48.0f * s;
    auto hint = [&](int shape, const char* text) {
        Ps5::ShapeGlyph(dl, ImVec2(x + 6.0f * s, y + 7.0f * s), 11.0f * s, shape,
            IM_COL32(150, 162, 182, 210), 1.25f * s);
        x += 19.0f * s;
        Ps5::Text(dl, fonts_.regular, 10.0f * s, ImVec2(x, y), IM_COL32(150, 162, 182, 210), text);
        x += Ps5::Measure(fonts_.regular, 10.0f * s, text).x + 24.0f * s;
    };
    auto keycap = [&](const char* key, const char* text) {
        const float keyWidth = (std::max)(28.0f * s, Ps5::Measure(fonts_.semibold, 8.5f * s, key).x +
            12.0f * s);
        Ps5::RoundRect(dl, ImVec2(x, y + 1.0f * s), ImVec2(x + keyWidth, y + 16.0f * s),
            4.0f * s, IM_COL32(255, 255, 255, 20));
        Ps5::RoundRectOutline(dl, ImVec2(x, y + 1.0f * s), ImVec2(x + keyWidth, y + 16.0f * s),
            4.0f * s, IM_COL32(255, 255, 255, 35), 1.0f);
        Ps5::TextCenteredX(dl, fonts_.semibold, 8.5f * s, x + keyWidth * 0.5f, y + 4.0f * s,
            IM_COL32(190, 200, 216, 235), key);
        x += keyWidth + 8.0f * s;
        Ps5::Text(dl, fonts_.regular, 10.0f * s, ImVec2(x, y), IM_COL32(150, 162, 182, 210), text);
        x += Ps5::Measure(fonts_.regular, 10.0f * s, text).x + 24.0f * s;
    };

    const bool showOptionsHint = screen_ == Screen::Home && FocusedGame() != nullptr &&
        overlay_ == Overlay::None && !showConsole_;
    hint(0, "Play");
    hint(1, "Back");
    if (showOptionsHint) hint(3, "Options");
    keycap("TAB", "Control Center");
    keycap("F12", "Console");

    Ps5::TextRight(dl, fonts_.regular, 9.5f * s, display.x - 48.0f * s, y + 2.0f * s,
        IM_COL32(105, 116, 134, 190), TitleCount(games_.size()));
}

void MainWindow::RenderRunningPill(ImDrawList* dl, bool interactive) {
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float s = UiScale();
    const std::string label = "Running  " + Ps5::Ellipsize(fonts_.semibold, 10.5f * s,
        activeGameTitle_.empty() ? activeGamePath_ : activeGameTitle_, 240.0f * s);
    const float labelWidth = Ps5::Measure(fonts_.semibold, 10.5f * s, label).x;
    const float width = labelWidth + 168.0f * s;
    const float height = 32.0f * s;
    const ImVec2 min(display.x * 0.5f - width * 0.5f, 78.0f * s);
    const ImVec2 max(min.x + width, min.y + height);

    Ps5::RoundRect(dl, min, max, height * 0.5f, IM_COL32(14, 20, 31, 226));
    Ps5::RoundRectOutline(dl, min, max, height * 0.5f, IM_COL32(255, 255, 255, 30), 1.0f);
    dl->AddCircleFilled(ImVec2(min.x + 17.0f * s, min.y + height * 0.5f), 3.4f * s,
        IM_COL32(92, 220, 150, 255), 10);
    Ps5::Text(dl, fonts_.semibold, 10.5f * s, ImVec2(min.x + 27.0f * s, min.y + 9.0f * s),
        Ps5::Theme::Text, label);

    if (!interactive) return;
    const float buttonY = min.y + 5.0f * s;
    const ImVec2 resumeMin(min.x + width - 142.0f * s, buttonY);
    const ImVec2 resumeSize(62.0f * s, 22.0f * s);
    ImGui::SetCursorScreenPos(resumeMin);
    const bool resume = ImGui::InvisibleButton("##pill_resume", resumeSize);
    const bool resumeHovered = ImGui::IsItemHovered();
    if (resumeHovered) {
        Ps5::RoundRect(dl, resumeMin,
            ImVec2(resumeMin.x + resumeSize.x, resumeMin.y + resumeSize.y), 11.0f * s,
            IM_COL32(255, 255, 255, 22));
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    }
    Ps5::TextCenteredX(dl, fonts_.semibold, 9.5f * s, resumeMin.x + resumeSize.x * 0.5f,
        resumeMin.y + 5.0f * s, Ps5::Theme::Text, "Resume");
    if (resume) {
        SetScreen(Screen::Game);
        return;
    }

    const ImVec2 closeMin(min.x + width - 74.0f * s, buttonY);
    const ImVec2 closeSize(56.0f * s, 22.0f * s);
    ImGui::SetCursorScreenPos(closeMin);
    const bool close = ImGui::InvisibleButton("##pill_close", closeSize);
    const bool closeHovered = ImGui::IsItemHovered();
    if (closeHovered) {
        Ps5::RoundRect(dl, closeMin,
            ImVec2(closeMin.x + closeSize.x, closeMin.y + closeSize.y), 11.0f * s,
            IM_COL32(255, 255, 255, 22));
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    }
    Ps5::TextCenteredX(dl, fonts_.semibold, 9.5f * s, closeMin.x + closeSize.x * 0.5f,
        closeMin.y + 5.0f * s, IM_COL32(168, 179, 196, 240), "Close");
    if (close && executionTask_) {
        executionTask_->RequestStop();
        closingGame_ = true;
        LOG_WARNING("GUI", "Close requested from the home screen.");
    }
}

// ---------------------------------------------------------------------------
// Game
// ---------------------------------------------------------------------------

void MainWindow::RenderGame(ImDrawList* dl) {
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float s = UiScale();

    dl->AddRectFilled(ImVec2(0.0f, 0.0f), display, IM_COL32(0, 0, 0, 255));

    if (frameTexture_ && displayedFrame_ && displayedFrame_->width > 0 &&
        displayedFrame_->height > 0) {
        const float imageAspect = static_cast<float>(displayedFrame_->width) /
            static_cast<float>(displayedFrame_->height);
        const float screenAspect = display.x / display.y;
        float drawWidth = display.x;
        float drawHeight = display.y;
        if (imageAspect > screenAspect) {
            drawHeight = display.x / imageAspect;
        } else {
            drawWidth = display.y * imageAspect;
        }
        const ImVec2 p0((display.x - drawWidth) * 0.5f, (display.y - drawHeight) * 0.5f);
        const ImVec2 p1(p0.x + drawWidth, p0.y + drawHeight);
        dl->AddImage(static_cast<ImTextureID>(reinterpret_cast<intptr_t>(frameTexture_)), p0, p1);
    } else {
        const GameEntry* active = GameByPath(activeGamePath_);
        const ImVec4 accent = active
            ? Ps5::AccentFor(active->titleId.empty() ? active->title : active->titleId)
            : Ps5::AccentFor(activeGameTitle_);
        Ps5::Ambient(dl, display, s, accent, uiTime_);

        const std::string title = activeGameTitle_.empty() ? "Application" : activeGameTitle_;
        const std::string mono = Monogram(title);
        const float monoSize = display.y * 0.34f;
        const ImVec2 monoMeasure = Ps5::Measure(fonts_.light, monoSize, mono);
        Ps5::Text(dl, fonts_.light, monoSize,
            ImVec2(display.x * 0.5f - monoMeasure.x * 0.5f, display.y * 0.40f - monoMeasure.y * 0.5f),
            IM_COL32(255, 255, 255, 12), mono);

        const float centerY = display.y * 0.34f;
        Ps5::TextCenteredX(dl, fonts_.semibold, 9.0f * s, display.x * 0.5f, centerY,
            IM_COL32(90, 170, 255, 235), "PS5");
        Ps5::TextCenteredX(dl, fonts_.light, 30.0f * s, display.x * 0.5f, centerY + 20.0f * s,
            Ps5::Theme::Text, Ps5::Ellipsize(fonts_.light, 30.0f * s, title, display.x * 0.7f));

        const float spinnerY = display.y * 0.56f;
        Ps5::Spinner(dl, ImVec2(display.x * 0.5f, spinnerY), 14.0f * s,
            IM_COL32(255, 255, 255, 220), uiTime_, 2.0f * s);

        std::string status = "Starting application...";
        if (runtime_) {
            switch (runtime_->GetState()) {
                case Core::Runtime::RuntimeState::Loading:
                    status = "Loading application..."; break;
                case Core::Runtime::RuntimeState::Initializing:
                    status = "Initializing application..."; break;
                case Core::Runtime::RuntimeState::Running:
                    status = "Waiting for the first frame..."; break;
                case Core::Runtime::RuntimeState::Stopping:
                    status = "Closing application..."; break;
                case Core::Runtime::RuntimeState::Failed:
                    status = "The application stopped unexpectedly."; break;
                default:
                    status = "Starting application..."; break;
            }
        }
        Ps5::TextCenteredX(dl, fonts_.regular, 11.0f * s, display.x * 0.5f,
            spinnerY + 28.0f * s, IM_COL32(160, 174, 194, 235), status);

        if (uiTime_ - gameStartTime_ > 8.0f) {
            Ps5::TextCenteredX(dl, fonts_.regular, 9.5f * s, display.x * 0.5f,
                spinnerY + 54.0f * s, IM_COL32(120, 134, 154, 210),
                "This title has not produced a frame yet. Open the control centre with Tab.");
        }
    }

    // Keep a faint, permanent affordance after the initial hint fades out, so
    // a title that grabs no input can always be left with the keyboard or pad.
    const float hintAlpha = 0.28f + 0.72f * (1.0f - SmoothStep(6.0f, 9.0f, screenTime_));
    if (hintAlpha > 0.01f && overlay_ == Overlay::None && !closeRequested_) {
        const std::string text = "TAB   Control Center";
        const float width = Ps5::Measure(fonts_.semibold, 9.5f * s, text).x + 30.0f * s;
        const ImVec2 max(display.x - 30.0f * s, 30.0f * s + 30.0f * s);
        const ImVec2 min(max.x - width, 30.0f * s);
        Ps5::RoundRect(dl, min, max, 15.0f * s,
            IM_COL32(10, 14, 22, static_cast<int>(150.0f * hintAlpha)));
        Ps5::RoundRectOutline(dl, min, max, 15.0f * s,
            IM_COL32(255, 255, 255, static_cast<int>(25.0f * hintAlpha)), 1.0f);
        Ps5::TextCenteredX(dl, fonts_.semibold, 9.5f * s, (min.x + max.x) * 0.5f,
            min.y + 8.0f * s, IM_COL32(220, 228, 240, static_cast<int>(230.0f * hintAlpha)), text);
    }

    if (showStats_) {
        const std::string state = runtime_ ? Core::Runtime::RuntimeStateName(runtime_->GetState())
                                           : "Unavailable";
        const std::string frameDescription = displayedFrame_
            ? (std::to_string(displayedFrame_->width) + "x" +
               std::to_string(displayedFrame_->height))
            : std::string("no frame");
        char stats[192]{};
        std::snprintf(stats, sizeof(stats), "%s  |  %.0f FPS  |  %s", state.c_str(),
            ImGui::GetIO().Framerate, frameDescription.c_str());
        const float width = Ps5::Measure(fonts_.regular, 9.5f * s, stats).x + 24.0f * s;
        Ps5::RoundRect(dl, ImVec2(24.0f * s, 22.0f * s),
            ImVec2(24.0f * s + width, 22.0f * s + 26.0f * s), 6.0f * s,
            IM_COL32(8, 12, 20, 175));
        Ps5::Text(dl, fonts_.regular, 9.5f * s, ImVec2(36.0f * s, 30.0f * s),
            IM_COL32(190, 202, 220, 230), stats);
    }

    if (closingGame_) {
        dl->AddRectFilled(ImVec2(0.0f, 0.0f), display, IM_COL32(0, 0, 0, 190));
        Ps5::Spinner(dl, ImVec2(display.x * 0.5f, display.y * 0.46f), 17.0f * s,
            IM_COL32(255, 255, 255, 235), uiTime_, 2.2f * s);
        Ps5::TextCenteredX(dl, fonts_.semibold, 13.0f * s, display.x * 0.5f,
            display.y * 0.52f, Ps5::Theme::Text, "Closing application...");
        Ps5::TextCenteredX(dl, fonts_.regular, 10.0f * s, display.x * 0.5f,
            display.y * 0.56f, IM_COL32(150, 163, 182, 220), "Please wait");
    }
}

// ---------------------------------------------------------------------------
// Library
// ---------------------------------------------------------------------------

void MainWindow::RenderLibrary(ImDrawList* dl, bool interactive) {
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float s = UiScale();
    const float margin = 64.0f * s;

    Ps5::Ambient(dl, display, s, ambientTint_, uiTime_);
    dl->AddRectFilled(ImVec2(0.0f, 0.0f), display, IM_COL32(4, 7, 13, 190));

    const ImVec2 backCenter(46.0f * s, 46.0f * s);
    const float backRadius = 19.0f * s;
    dl->AddCircleFilled(backCenter, backRadius, IM_COL32(255, 255, 255, 16), 28);
    if (IconButton("##library_back", backCenter, backRadius, Ps5::Theme::Text,
            IconChevronLeft, interactive)) {
        SetScreen(Screen::Home);
    }

    Ps5::Text(dl, fonts_.light, 28.0f * s, ImVec2(88.0f * s, 26.0f * s),
        Ps5::Theme::Text, "Game Library");
    Ps5::Text(dl, fonts_.regular, 10.0f * s, ImVec2(90.0f * s, 62.0f * s),
        IM_COL32(145, 158, 178, 225), TitleCount(games_.size()));

    // Search pill.
    const float searchWidth = 320.0f * s;
    const float searchHeight = 38.0f * s;
    const ImVec2 searchMin(display.x - margin - searchWidth, 28.0f * s);
    const ImVec2 searchMax(searchMin.x + searchWidth, searchMin.y + searchHeight);
    const bool searchHovered = interactive && ImGui::IsMouseHoveringRect(searchMin, searchMax);
    Ps5::RoundRect(dl, searchMin, searchMax, searchHeight * 0.5f,
        searchHovered ? IM_COL32(16, 23, 36, 245) : IM_COL32(11, 16, 26, 235));
    Ps5::RoundRectOutline(dl, searchMin, searchMax, searchHeight * 0.5f,
        IM_COL32(255, 255, 255, searchHovered ? 55 : 30), 1.0f);
    Ps5::IconSearch(dl, ImVec2(searchMin.x + 21.0f * s, searchMin.y + searchHeight * 0.5f),
        15.0f * s, IM_COL32(150, 163, 182, 220), 1.4f * s);

    if (interactive) {
        ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
        ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
        ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.0f, 0.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
        ImGui::PushFont(fonts_.regular, 12.5f * s);
        ImGui::SetCursorScreenPos(ImVec2(searchMin.x + 38.0f * s,
            searchMin.y + searchHeight * 0.5f - 8.0f * s));
        ImGui::SetNextItemWidth(searchWidth - 56.0f * s);
        if (focusLibrarySearch_) {
            ImGui::SetKeyboardFocusHere();
            focusLibrarySearch_ = false;
        }
        ImGui::InputTextWithHint("##library_search", "Search", searchText_.data(),
            searchText_.size());
        ImGui::PopFont();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor(3);
    } else if (searchText_[0] != '\0') {
        Ps5::Text(dl, fonts_.regular, 12.5f * s,
            ImVec2(searchMin.x + 38.0f * s, searchMin.y + 11.0f * s),
            IM_COL32(230, 236, 246, 230), searchText_.data());
    }

    // Build the visible list after applying the search filter.
    const std::string filter = Lower(searchText_.data());
    libraryVisible_.clear();
    for (size_t i = 0; i < games_.size(); ++i) {
        const GameEntry& game = games_[i];
        if (!filter.empty()) {
            const std::string haystack = Lower(game.title + " " + game.titleId + " " + game.ebootPath);
            if (haystack.find(filter) == std::string::npos) continue;
        }
        libraryVisible_.push_back(static_cast<int>(i));
    }
    if (libraryVisible_.empty()) {
        libraryFocus_ = 0;
    } else {
        libraryFocus_ = std::clamp(libraryFocus_, 0, static_cast<int>(libraryVisible_.size()) - 1);
    }

    const float top = 120.0f * s;
    const float bottom = display.y - 48.0f * s;
    const float viewHeight = (std::max)(80.0f * s, bottom - top);
    const float gap = 24.0f * s;
    const float avail = display.x - margin * 2.0f;
    int columns = static_cast<int>((avail + gap) / (232.0f * s + gap));
    columns = std::clamp(columns, 2, 6);
    libraryColumns_ = columns;
    const float cardWidth = (avail - gap * static_cast<float>(columns - 1)) /
        static_cast<float>(columns);
    const float labelHeight = 52.0f * s;
    const float rowHeight = cardWidth + labelHeight + gap;
    const int rows = static_cast<int>((libraryVisible_.size() +
        static_cast<size_t>(columns) - 1) / static_cast<size_t>(columns));
    const float contentHeight = static_cast<float>(rows) * rowHeight;
    const float maxScroll = (std::max)(0.0f, contentHeight - viewHeight);

    if (interactive && ImGui::IsMouseHoveringRect(ImVec2(0.0f, top), ImVec2(display.x, bottom))) {
        libraryScroll_ -= ImGui::GetIO().MouseWheel * 90.0f * s;
    }
    libraryScroll_ = std::clamp(libraryScroll_, 0.0f, maxScroll);

    if (libraryFocusMoved_ && !libraryVisible_.empty()) {
        const int row = libraryFocus_ / columns;
        const int column = libraryFocus_ % columns;
        const float cardTop = static_cast<float>(row) * rowHeight;
        const float cardBottom = cardTop + cardWidth + labelHeight;
        (void)column;
        if (cardTop < libraryScroll_) libraryScroll_ = cardTop;
        if (cardBottom > libraryScroll_ + viewHeight) libraryScroll_ = cardBottom - viewHeight;
        libraryScroll_ = std::clamp(libraryScroll_, 0.0f, maxScroll);
        libraryFocusMoved_ = false;
    }

    if (libraryVisible_.empty()) {
        const ImVec2 center(display.x * 0.5f, display.y * 0.44f);
        Ps5::IconLibrary(dl, center, 58.0f * s, IM_COL32(180, 194, 214, 110), 1.6f * s);
        Ps5::TextCenteredX(dl, fonts_.light, 22.0f * s, display.x * 0.5f,
            center.y + 52.0f * s, Ps5::Theme::Text,
            games_.empty() ? "No games on this console" : "No matching games");
        Ps5::TextCenteredX(dl, fonts_.regular, 11.0f * s, display.x * 0.5f,
            center.y + 84.0f * s, IM_COL32(145, 158, 178, 225),
            games_.empty()
                ? "Add the folder that contains your extracted PS5 titles."
                : "Try a different search, or clear the search field.");
        if (games_.empty()) {
            if (PillButton("##library_scan", ImVec2(display.x * 0.5f - 168.0f * s,
                    center.y + 116.0f * s), ImVec2(160.0f * s, 42.0f * s),
                    "Scan now", true, interactive, false)) {
                ScanForGames(scanPath_.data());
            }
            if (PillButton("##library_settings", ImVec2(display.x * 0.5f + 8.0f * s,
                    center.y + 116.0f * s), ImVec2(160.0f * s, 42.0f * s),
                    "Game folder", false, interactive, false)) {
                settingsPage_ = SettingsPage::Library;
                SetScreen(Screen::Settings);
            }
        } else {
            if (PillButton("##library_clear", ImVec2(display.x * 0.5f - 80.0f * s,
                    center.y + 116.0f * s), ImVec2(160.0f * s, 42.0f * s),
                    "Clear search", true, interactive, false)) {
                searchText_[0] = '\0';
            }
        }
    } else {
        // Keep the grid inside its viewport so the bottom row never paints over
        // the hint bar.
        dl->PushClipRect(ImVec2(0.0f, top), ImVec2(display.x, bottom), true);
        for (size_t visible = 0; visible < libraryVisible_.size(); ++visible) {
            const int row = static_cast<int>(visible) / columns;
            const int column = static_cast<int>(visible) % columns;
            const float cardX = margin + static_cast<float>(column) * (cardWidth + gap);
            const float cardY = top + static_cast<float>(row) * rowHeight - libraryScroll_;
            if (cardY + cardWidth + labelHeight < top - 10.0f * s) continue;
            if (cardY > bottom + 10.0f * s) break;

            const GameEntry& game = games_[static_cast<size_t>(libraryVisible_[visible])];
            const ImVec2 min(cardX, cardY);
            const ImVec2 max(cardX + cardWidth, cardY + cardWidth);
            const float mouseY = ImGui::GetIO().MousePos.y;
            const bool hovered = interactive && mouseY >= top && mouseY <= bottom &&
                ImGui::IsMouseHoveringRect(ImVec2(cardX, cardY),
                    ImVec2(cardX + cardWidth, cardY + cardWidth + labelHeight));
            if (hovered) {
                libraryFocus_ = static_cast<int>(visible);
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            }
            const float focus = (interactive && static_cast<int>(visible) == libraryFocus_)
                ? 1.0f : 0.0f;
            SDL_Texture* artwork = ArtTextureFor(game.coverPath);
            Ps5::Cover(dl, min, max, 14.0f * s, game.title, game.titleId,
                Ps5::AccentFor(game.titleId.empty() ? game.title : game.titleId),
                focus, static_cast<int>(visible),
                artwork ? TextureId(artwork) : static_cast<ImTextureID>(0));

            const std::string title = game.title.empty() ? game.titleId : game.title;
            Ps5::Text(dl, fonts_.semibold, 12.5f * s, ImVec2(cardX + 2.0f * s,
                max.y + 9.0f * s), Ps5::Theme::Text,
                Ps5::Ellipsize(fonts_.semibold, 12.5f * s, title, cardWidth - 4.0f * s));
            const std::string subtitle = !game.status.empty()
                ? game.status
                : (game.titleId.empty() ? "Unknown title ID" : game.titleId);
            Ps5::Text(dl, fonts_.regular, 9.0f * s, ImVec2(cardX + 2.0f * s,
                max.y + 26.0f * s), IM_COL32(132, 145, 165, 210),
                Ps5::Ellipsize(fonts_.regular, 9.0f * s, subtitle, cardWidth - 4.0f * s));
            dl->AddRectFilled(ImVec2(cardX + 2.0f * s, max.y + 42.0f * s),
                ImVec2(cardX + 4.0f * s, max.y + 46.0f * s), IM_COL32(70, 150, 255, 190));

            if (hovered && ImGui::IsMouseClicked(0)) {
                dl->PopClipRect();
                LaunchGame(game.ebootPath);
                return;
            }
        }
        dl->PopClipRect();

        if (maxScroll > 1.0f) {
            const float trackX = display.x - 26.0f * s;
            const float trackWidth = 3.0f * s;
            const float thumbHeight = (std::max)(36.0f * s, viewHeight * (viewHeight / contentHeight));
            const float thumbY = top + (viewHeight - thumbHeight) * (libraryScroll_ / maxScroll);
            Ps5::RoundRect(dl, ImVec2(trackX, top), ImVec2(trackX + trackWidth, bottom),
                trackWidth * 0.5f, IM_COL32(255, 255, 255, 14));
            Ps5::RoundRect(dl, ImVec2(trackX, thumbY), ImVec2(trackX + trackWidth, thumbY + thumbHeight),
                trackWidth * 0.5f, IM_COL32(255, 255, 255, 80));
        }
    }

    const float hintY = display.y - 28.0f * s;
    Ps5::ShapeGlyph(dl, ImVec2(margin + 6.0f * s, hintY + 6.0f * s), 10.0f * s, 1,
        IM_COL32(140, 153, 172, 210), 1.2f * s);
    Ps5::Text(dl, fonts_.regular, 9.5f * s, ImVec2(margin + 19.0f * s, hintY),
        IM_COL32(140, 153, 172, 210), "Back");
    Ps5::Text(dl, fonts_.regular, 9.5f * s, ImVec2(margin + 82.0f * s, hintY),
        IM_COL32(140, 153, 172, 210), "Enter  Start   •   Click a cover to start");
}

// ---------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------

void MainWindow::RenderSettings(ImDrawList* dl, bool interactive) {
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float s = UiScale();
    const float margin = 64.0f * s;
    const int settingsItems = SettingsItemCount();
    settingsFocus_ = settingsItems > 0 ? std::clamp(settingsFocus_, 0, settingsItems - 1) : 0;

    Ps5::Ambient(dl, display, s, ImVec4(0.09f, 0.20f, 0.38f, 1.0f), uiTime_);
    dl->AddRectFilled(ImVec2(0.0f, 0.0f), display, IM_COL32(4, 7, 13, 190));

    const ImVec2 backCenter(46.0f * s, 46.0f * s);
    const float backRadius = 19.0f * s;
    dl->AddCircleFilled(backCenter, backRadius, IM_COL32(255, 255, 255, 16), 28);
    if (IconButton("##settings_back", backCenter, backRadius, Ps5::Theme::Text,
            IconChevronLeft, interactive)) {
        SetScreen(Screen::Home);
    }

    Ps5::Text(dl, fonts_.light, 28.0f * s, ImVec2(88.0f * s, 26.0f * s),
        Ps5::Theme::Text, "Settings");
    Ps5::Text(dl, fonts_.regular, 9.5f * s, ImVec2(90.0f * s, 62.0f * s),
        IM_COL32(140, 153, 172, 215), std::string("System software ") + kVersion);
    Ps5::TextRight(dl, fonts_.regular, 10.0f * s, display.x - margin, 34.0f * s,
        IM_COL32(150, 163, 182, 210), LocalClock());

    const float navX = margin;
    const float navY = 126.0f * s;
    const float navWidth = 248.0f * s;
    const float navHeight = 44.0f * s;
    struct NavItem { SettingsPage page; const char* label; IconFn icon; };
    const NavItem items[] = {
        { SettingsPage::System,  "System",  Ps5::IconSliders },
        { SettingsPage::Display, "Display", Ps5::IconMonitor },
        { SettingsPage::Library, "Library", Ps5::IconFolder  },
        { SettingsPage::About,   "About",   Ps5::IconInfo    },
    };

    for (int i = 0; i < 4; ++i) {
        const ImVec2 itemMin(navX, navY + static_cast<float>(i) * (navHeight + 4.0f * s));
        const ImVec2 itemMax(itemMin.x + navWidth, itemMin.y + navHeight);
        const bool selected = settingsPage_ == items[i].page;
        const bool hovered = interactive && ImGui::IsMouseHoveringRect(itemMin, itemMax);
        if (selected || hovered) {
            Ps5::RoundRect(dl, itemMin, itemMax, 9.0f * s,
                selected ? IM_COL32(255, 255, 255, 18) : IM_COL32(255, 255, 255, 8));
        }
        if (selected) {
            Ps5::RoundRect(dl, ImVec2(itemMin.x, itemMin.y + 9.0f * s),
                ImVec2(itemMin.x + 3.0f * s, itemMax.y - 9.0f * s), 1.5f * s,
                IM_COL32(80, 160, 255, 245));
        }
        items[i].icon(dl, ImVec2(itemMin.x + 24.0f * s, itemMin.y + navHeight * 0.5f),
            18.0f * s, selected ? Ps5::Theme::Text : IM_COL32(140, 153, 172, 220), 1.4f * s);
        Ps5::Text(dl, selected ? fonts_.semibold : fonts_.regular, 13.5f * s,
            ImVec2(itemMin.x + 48.0f * s, itemMin.y + 13.0f * s),
            selected ? Ps5::Theme::Text : IM_COL32(170, 181, 198, 235), items[i].label);
        if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (hovered && ImGui::IsMouseClicked(0)) {
            settingsPage_ = items[i].page;
            settingsFocus_ = 0;
        }
    }

    const float dividerX = navX + navWidth + 28.0f * s;
    dl->AddLine(ImVec2(dividerX, navY), ImVec2(dividerX, display.y - 58.0f * s),
        IM_COL32(255, 255, 255, 14), 1.0f);

    const float contentX = dividerX + 34.0f * s;
    const float contentWidth = display.x - contentX - margin;
    float y = 112.0f * s;

    auto pageTitle = [&](const char* title) {
        Ps5::Text(dl, fonts_.semibold, 18.0f * s, ImVec2(contentX, y), Ps5::Theme::Text, title);
        dl->AddLine(ImVec2(contentX, y + 30.0f * s),
            ImVec2(contentX + 44.0f * s, y + 30.0f * s), IM_COL32(70, 150, 255, 220), 2.0f * s);
        y += 50.0f * s;
    };

    auto infoRow = [&](const char* label, const std::string& value) {
        Ps5::Text(dl, fonts_.regular, 12.0f * s, ImVec2(contentX, y + 12.0f * s),
            IM_COL32(185, 196, 212, 240), label);
        Ps5::TextRight(dl, fonts_.regular, 11.0f * s, contentX + contentWidth, y + 12.0f * s,
            IM_COL32(140, 153, 172, 220), value);
        dl->AddLine(ImVec2(contentX, y + 46.0f * s),
            ImVec2(contentX + contentWidth, y + 46.0f * s), IM_COL32(255, 255, 255, 12), 1.0f);
        y += 48.0f * s;
    };

    switch (settingsPage_) {
        case SettingsPage::System: {
            pageTitle("System");
            SettingToggle("##set_boot", ImVec2(contentX, y), contentWidth,
                "Boot sequence", "Play the start-up animation and health notice when the console starts.",
                &bootEnabled_, 0, settingsFocus_ == 0);
            y += 64.0f * s;
            if (SettingsActionRow("##set_console", ImVec2(contentX, y), contentWidth,
                    "Developer console", "Inspect loader, HLE and VideoOut messages.",
                    "Open  (F12)", interactive, settingsFocus_ == 1)) {
                consoleAutoScroll_ = true;
                showConsole_ = true;
            }
            y += 64.0f * s;
            SettingToggle("##set_stats", ImVec2(contentX, y), contentWidth,
                "Performance overlay", "Show the runtime state and frame rate while a title is running.",
                &showStats_, 1, settingsFocus_ == 2);
            break;
        }
        case SettingsPage::Display: {
            pageTitle("Display");
            bool fullscreen = fullscreen_;
            if (SettingToggle("##set_fullscreen", ImVec2(contentX, y), contentWidth,
                    "Fullscreen", "Use the whole display. Shortcut: F11.", &fullscreen, 2,
                    settingsFocus_ == 0)) {
                ToggleFullscreen();
            }
            y += 64.0f * s;
            int windowWidth = 1280;
            int windowHeight = 720;
            if (window_) SDL_GetWindowSize(window_, &windowWidth, &windowHeight);
            infoRow("Window", std::to_string(windowWidth) + " x " + std::to_string(windowHeight));
            infoRow("Interface scale", std::to_string(static_cast<int>(UiScale() * 100.0f)) + " %");
            infoRow("Renderer", "SDL3  •  hardware");
            infoRow("Frame pacing", "V-Sync");
            break;
        }
        case SettingsPage::Library: {
            pageTitle("Game library");
            Ps5::Text(dl, fonts_.regular, 12.5f * s, ImVec2(contentX, y), Ps5::Theme::Text,
                "Game folder");
            Ps5::Text(dl, fonts_.regular, 9.5f * s, ImVec2(contentX, y + 18.0f * s),
                IM_COL32(140, 153, 172, 215),
                "Layra searches this folder recursively for eboot.bin, ELF, SELF and executable BIN files.");
            const float inputY = y + 42.0f * s;
            const float inputHeight = 40.0f * s;
            const float inputWidth = contentWidth - 280.0f * s;
            const ImVec2 inputMin(contentX, inputY);
            const ImVec2 inputMax(inputMin.x + inputWidth, inputMin.y + inputHeight);
            const bool folderFocused = interactive && settingsFocus_ == 0;
            const bool inputHovered = interactive && ImGui::IsMouseHoveringRect(inputMin, inputMax);
            Ps5::RoundRect(dl, inputMin, inputMax, 10.0f * s,
                (inputHovered || folderFocused) ? IM_COL32(16, 23, 36, 245)
                                                : IM_COL32(11, 16, 26, 235));
            Ps5::RoundRectOutline(dl, inputMin, inputMax, 10.0f * s,
                IM_COL32(255, 255, 255, inputHovered ? 50 : (folderFocused ? 95 : 26)),
                folderFocused ? 1.5f : 1.0f);
            if (interactive) {
                ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
                ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
                ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
                ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.0f, 0.0f));
                ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
                ImGui::PushFont(fonts_.regular, 11.5f * s);
                ImGui::SetCursorScreenPos(ImVec2(inputMin.x + 14.0f * s,
                    inputMin.y + inputHeight * 0.5f - 7.0f * s));
                if (focusFolderField_) {
                    ImGui::SetKeyboardFocusHere();
                    focusFolderField_ = false;
                }
                ImGui::SetNextItemWidth(inputWidth - 28.0f * s);
                ImGui::InputTextWithHint("##game_folder", "C:/Games/My PS5 Title",
                    scanPath_.data(), scanPath_.size());
                ImGui::PopFont();
                ImGui::PopStyleVar(2);
                ImGui::PopStyleColor(3);
            } else {
                Ps5::Text(dl, fonts_.regular, 11.5f * s,
                    ImVec2(inputMin.x + 14.0f * s, inputMin.y + 12.0f * s),
                    IM_COL32(200, 210, 226, 230), scanPath_.data());
            }
            const float browseX = inputMax.x + 12.0f * s;
            if (PillButton("##set_browse", ImVec2(browseX, inputY),
                    ImVec2(112.0f * s, inputHeight), "Browse...", false, interactive, false,
                    settingsFocus_ == 1)) {
                OpenFolderDialog();
            }
            if (PillButton("##set_scan", ImVec2(browseX + 120.0f * s, inputY),
                    ImVec2(148.0f * s, inputHeight), "Scan now", true, interactive, false,
                    settingsFocus_ == 2)) {
                ScanForGames(scanPath_.data());
            }
            y = inputY + 58.0f * s;
            Ps5::Text(dl, fonts_.regular, 10.5f * s, ImVec2(contentX, y),
                IM_COL32(150, 163, 182, 225), TitleCount(games_.size()) + " discovered");
            if (!lastScanRoot_.empty()) {
                Ps5::Text(dl, fonts_.regular, 9.0f * s, ImVec2(contentX, y + 18.0f * s),
                    IM_COL32(105, 118, 138, 210),
                    "Last scan: " + Ps5::Ellipsize(fonts_.regular, 9.0f * s, lastScanRoot_,
                        contentWidth));
            }
            y += 50.0f * s;
            if (SettingsActionRow("##set_open_library", ImVec2(contentX, y), contentWidth,
                    "Open game library", "Browse every discovered title with cover art.",
                    "Open", interactive, settingsFocus_ == 3)) {
                SetScreen(Screen::Library);
            }
            y += 64.0f * s;
            if (SettingsActionRow("##set_open_file", ImVec2(contentX, y), contentWidth,
                    "Open an executable directly",
                    "Launch an eboot.bin, ELF or SELF from any folder.", "Browse", interactive,
                    settingsFocus_ == 4)) {
                OpenExecutableDialog();
            }
            break;
        }
        case SettingsPage::About: {
            pageTitle("About");
            Ps5::Text(dl, fonts_.light, 26.0f * s, ImVec2(contentX, y), Ps5::Theme::Text,
                "LayraPS5");
            Ps5::Text(dl, fonts_.regular, 10.5f * s, ImVec2(contentX, y + 36.0f * s),
                IM_COL32(150, 163, 182, 225), "PlayStation 5 emulation project");
            y += 68.0f * s;
            infoRow("Version", kVersion);
            infoRow("Build", std::string(__DATE__) + "  " + __TIME__);
            infoRow("Tech", "SDL3  •  Dear ImGui  •  Zydis  •  AsmJit");
            y += 8.0f * s;
            for (const std::string& line : Ps5::Wrap(fonts_.regular, 10.0f * s,
                    "LayraPS5 is an independent emulation project. It is not affiliated with, "
                    "endorsed by, or sponsored by Sony Interactive Entertainment. PlayStation, "
                    "PS5 and related marks are trademarks of Sony Interactive Entertainment Inc. "
                    "No Sony firmware, keys, artwork or fonts are included with this software. "
                    "Use only software you own.",
                    contentWidth)) {
                Ps5::Text(dl, fonts_.regular, 10.0f * s, ImVec2(contentX, y),
                    IM_COL32(115, 128, 148, 220), line);
                y += 16.0f * s;
            }
            break;
        }
    }

    const float hintY = display.y - 28.0f * s;
    Ps5::ShapeGlyph(dl, ImVec2(margin + 6.0f * s, hintY + 6.0f * s), 10.0f * s, 1,
        IM_COL32(140, 153, 172, 210), 1.2f * s);
    Ps5::Text(dl, fonts_.regular, 9.5f * s, ImVec2(margin + 19.0f * s, hintY),
        IM_COL32(140, 153, 172, 210), "Back");
    Ps5::Text(dl, fonts_.regular, 9.5f * s, ImVec2(margin + 82.0f * s, hintY),
        IM_COL32(140, 153, 172, 210),
        "Arrows  Navigate   •   Enter  Change   •   Left / Right  Page");
}

// ---------------------------------------------------------------------------
// Console
// ---------------------------------------------------------------------------

void MainWindow::RenderConsole(ImDrawList* dl) {
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float s = UiScale();
    const float panelHeight = (std::min)(display.y * 0.52f, 330.0f * s);
    const ImVec2 panelMin(0.0f, display.y - panelHeight);
    const ImVec2 panelMax(display.x, display.y);

    dl->AddRectFilled(panelMin, panelMax, IM_COL32(6, 9, 15, 250));
    dl->AddLine(ImVec2(panelMin.x, panelMin.y), ImVec2(panelMax.x, panelMin.y),
        IM_COL32(255, 255, 255, 30), 1.0f);

    const float consoleTitleX = 26.0f * s;
    const float consoleTitleWidth = Ps5::Measure(fonts_.semibold, 12.0f * s,
        "Developer Console").x;
    Ps5::Text(dl, fonts_.semibold, 12.0f * s, ImVec2(consoleTitleX, panelMin.y + 16.0f * s),
        Ps5::Theme::Text, "Developer Console");
    const float consoleCountX = consoleTitleX + consoleTitleWidth + 12.0f * s;
    const std::string consoleCount = std::to_string(Logging::Log::Instance().Count()) + " lines";
    Ps5::Text(dl, fonts_.regular, 9.0f * s, ImVec2(consoleCountX, panelMin.y + 19.0f * s),
        IM_COL32(120, 133, 153, 220), consoleCount);
    const std::string logFilePath = Logging::Log::Instance().FilePath();
    if (!logFilePath.empty()) {
        const float logLabelX = consoleCountX + Ps5::Measure(fonts_.regular, 9.0f * s,
            consoleCount).x + 22.0f * s;
        const float logLabelWidth = display.x - 278.0f * s - logLabelX;
        if (logLabelWidth > 80.0f * s) {
            Ps5::Text(dl, fonts_.regular, 9.0f * s, ImVec2(logLabelX, panelMin.y + 19.0f * s),
                IM_COL32(105, 118, 138, 215),
                Ps5::Ellipsize(fonts_.regular, 9.0f * s, "Log: " + logFilePath, logLabelWidth));
        }
    }

    const float buttonY = panelMin.y + 13.0f * s;
    const float buttonHeight = 22.0f * s;
    auto headerButton = [&](const char* id, float x, float width, const std::string& label,
                            bool active) {
        const ImVec2 min(x, buttonY);
        ImGui::SetCursorScreenPos(min);
        const bool clicked = ImGui::InvisibleButton(id, ImVec2(width, buttonHeight));
        const bool hovered = ImGui::IsItemHovered();
        Ps5::RoundRect(dl, min, ImVec2(min.x + width, min.y + buttonHeight), 11.0f * s,
            active ? IM_COL32(48, 82, 132, 230) : (hovered ? IM_COL32(255, 255, 255, 24)
                                                           : IM_COL32(255, 255, 255, 12)));
        Ps5::TextCenteredX(dl, fonts_.regular, 9.0f * s, min.x + width * 0.5f,
            min.y + 5.0f * s, active ? Ps5::Theme::Text : IM_COL32(160, 173, 192, 235), label);
        if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        return clicked;
    };

    if (headerButton("##console_auto", display.x - 268.0f * s, 86.0f * s,
            "Auto-scroll", consoleAutoScroll_)) {
        consoleAutoScroll_ = !consoleAutoScroll_;
    }
    if (headerButton("##console_clear", display.x - 172.0f * s, 60.0f * s, "Clear", false)) {
        Logging::Log::Instance().Clear();
    }
    if (headerButton("##console_close", display.x - 100.0f * s, 62.0f * s, "Close", false)) {
        showConsole_ = false;
        return;
    }

    const ImVec2 logMin(24.0f * s, panelMin.y + 46.0f * s);
    const ImVec2 logMax(display.x - 24.0f * s, display.y - 12.0f * s);
    ImGui::SetCursorScreenPos(logMin);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 8.0f * s);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 2.0f * s));
    ImGui::PushFont(fonts_.regular, 10.0f * s);
    ImGui::BeginChild("##console_scroll", ImVec2(logMax.x - logMin.x, logMax.y - logMin.y),
        ImGuiChildFlags_None, ImGuiWindowFlags_HorizontalScrollbar);
    const auto logs = Logging::Log::Instance().Snapshot();
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(logs.size()));
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            const auto& entry = logs[static_cast<size_t>(i)];
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(
                IM_COL32(95, 106, 124, 230)));
            ImGui::TextUnformatted(entry.timestamp.c_str());
            ImGui::PopStyleColor();
            ImGui::SameLine(0.0f, 8.0f * s);
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(
                LevelColor(entry.level)));
            ImGui::TextUnformatted(entry.category.c_str());
            ImGui::PopStyleColor();
            ImGui::SameLine(0.0f, 8.0f * s);
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(
                entry.level == Logging::LogLevel::Error ? IM_COL32(246, 150, 154, 255)
                                                        : IM_COL32(205, 214, 228, 245)));
            ImGui::TextUnformatted(entry.message.c_str());
            ImGui::PopStyleColor();
        }
    }
    if (ImGui::IsWindowHovered() && ImGui::GetIO().MouseWheel > 0.0f) {
        consoleAutoScroll_ = false;
    }
    if (consoleAutoScroll_) {
        ImGui::SetScrollHereY(1.0f);
    }
    ImGui::EndChild();
    ImGui::PopFont();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
}

// ---------------------------------------------------------------------------
// Overlays
// ---------------------------------------------------------------------------

void MainWindow::RenderOverlays(ImDrawList* dl) {
    switch (overlay_) {
        case Overlay::ControlCenter: RenderControlCenter(dl); break;
        case Overlay::PowerMenu:     RenderPowerMenu(dl); break;
        case Overlay::Notifications: RenderNotifications(dl); break;
        case Overlay::GameOptions:   RenderGameOptions(dl); break;
        case Overlay::Error:         RenderError(dl); break;
        case Overlay::None:          break;
    }
}

void MainWindow::RenderControlCenter(ImDrawList* dl) {
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float s = UiScale();
    const float a = Clamp01(overlayAnim_);
    if (a <= 0.001f) return;

    dl->AddRectFilled(ImVec2(0.0f, 0.0f), display,
        IM_COL32(0, 0, 0, static_cast<int>(168.0f * a)));
    const float panelHeight = 256.0f * s;
    const float panelY = display.y - panelHeight * a;
    Ps5::RoundRect(dl, ImVec2(0.0f, panelY), ImVec2(display.x, display.y + 30.0f * s),
        26.0f * s, IM_COL32(9, 13, 21, static_cast<int>(248.0f * a)));
    dl->AddLine(ImVec2(0.0f, panelY), ImVec2(display.x, panelY),
        IM_COL32(255, 255, 255, static_cast<int>(34.0f * a)), 1.0f);
    Ps5::RoundRect(dl, ImVec2(display.x * 0.5f - 20.0f * s, panelY + 9.0f * s),
        ImVec2(display.x * 0.5f + 20.0f * s, panelY + 12.0f * s), 1.5f * s,
        IM_COL32(255, 255, 255, static_cast<int>(65.0f * a)));

    const ImVec2 avatarCenter(52.0f * s, panelY + 38.0f * s);
    const Profile& profile = profiles_[static_cast<size_t>(activeProfile_)];
    dl->AddCircleFilled(avatarCenter, 15.0f * s,
        Ps5::WithAlpha(Ps5::Mix(IM_COL32(30, 42, 64, 255),
                 Ps5::ToColor(profile.accent, 1.0f), 0.62f), a), 28);
    Ps5::IconUser(dl, avatarCenter, 15.0f * s,
        IM_COL32(245, 249, 255, static_cast<int>(235.0f * a)), 1.4f * s);
    Ps5::Text(dl, fonts_.semibold, 11.5f * s, ImVec2(76.0f * s, panelY + 24.0f * s),
        IM_COL32(240, 245, 252, static_cast<int>(245.0f * a)), profile.name);
    Ps5::Text(dl, fonts_.regular, 8.5f * s, ImVec2(76.0f * s, panelY + 40.0f * s),
        IM_COL32(135, 148, 168, static_cast<int>(210.0f * a)), profile.tag);
    Ps5::TextRight(dl, fonts_.regular, 10.0f * s, display.x - 52.0f * s,
        panelY + 30.0f * s, IM_COL32(170, 181, 198, static_cast<int>(225.0f * a)), LocalClock());

    const auto cards = ControlCenterRows();
    SyncOverlayFocus(cards);

    const float cardWidth = 124.0f * s;
    const float cardHeight = 98.0f * s;
    const float gap = 14.0f * s;
    const float totalWidth = static_cast<float>(cards.size()) * cardWidth +
        static_cast<float>(cards.size() - 1) * gap;
    float cardX = (display.x - totalWidth) * 0.5f;
    const float cardY = panelY + 70.0f * s;

    int activated = -1;
    for (size_t i = 0; i < cards.size(); ++i) {
        const ImVec2 min(cardX, cardY);
        const ImVec2 max(cardX + cardWidth, cardY + cardHeight);
        const bool hovered = ImGui::IsMouseHoveringRect(min, max);
        if (hovered) {
            overlayFocus_ = static_cast<int>(i);
            overlayFocusAction_ = cards[i].action;
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        }
        const bool focused = static_cast<int>(i) == overlayFocus_;
        const bool highlighted = hovered || focused;
        Ps5::RoundRect(dl, min, max, 14.0f * s,
            highlighted ? IM_COL32(46, 58, 80, static_cast<int>(245.0f * a))
                        : IM_COL32(24, 31, 45, static_cast<int>(230.0f * a)));
        Ps5::RoundRectOutline(dl, min, max, 14.0f * s,
            IM_COL32(255, 255, 255, static_cast<int>((highlighted ? 54.0f : 22.0f) * a)),
            highlighted ? 1.5f : 1.0f);
        cards[i].icon(dl, ImVec2(cardX + cardWidth * 0.5f, cardY + 31.0f * s), 24.0f * s,
            IM_COL32(235, 241, 250, static_cast<int>(240.0f * a)), 1.5f * s);
        Ps5::TextCenteredX(dl, fonts_.regular, 9.5f * s, cardX + cardWidth * 0.5f,
            cardY + cardHeight - 25.0f * s,
            IM_COL32(205, 214, 228, static_cast<int>(235.0f * a)), cards[i].label);
        if (hovered && ImGui::IsMouseClicked(0)) activated = cards[i].action;
        cardX += cardWidth + gap;
    }

    if (activated >= 0) {
        ActivateControlCard(activated);
        return;
    }

    const float hintY = display.y - 28.0f * s;
    Ps5::ShapeGlyph(dl, ImVec2(52.0f * s, hintY + 6.0f * s), 10.0f * s, 0,
        IM_COL32(140, 153, 172, static_cast<int>(210.0f * a)), 1.2f * s);
    Ps5::Text(dl, fonts_.regular, 9.5f * s, ImVec2(68.0f * s, hintY),
        IM_COL32(140, 153, 172, static_cast<int>(210.0f * a)), "Select");
    Ps5::ShapeGlyph(dl, ImVec2(138.0f * s, hintY + 6.0f * s), 10.0f * s, 1,
        IM_COL32(140, 153, 172, static_cast<int>(210.0f * a)), 1.2f * s);
    Ps5::Text(dl, fonts_.regular, 9.5f * s, ImVec2(154.0f * s, hintY),
        IM_COL32(140, 153, 172, static_cast<int>(210.0f * a)), "Close");
    Ps5::TextRight(dl, fonts_.regular, 9.0f * s, display.x - 52.0f * s, hintY,
        IM_COL32(105, 118, 138, static_cast<int>(190.0f * a)),
        "ARROWS  Navigate   •   ENTER  Select   •   ESC  Close");

    if (ImGui::IsMouseClicked(0) && ImGui::GetIO().MousePos.y < panelY) {
        CloseOverlay();
    }
}

void MainWindow::RenderPowerMenu(ImDrawList* dl) {
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float s = UiScale();
    const float a = Clamp01(overlayAnim_);
    if (a <= 0.001f) return;

    dl->AddRectFilled(ImVec2(0.0f, 0.0f), display,
        IM_COL32(0, 0, 0, static_cast<int>(218.0f * a)));
    const float width = (std::min)(460.0f * s, display.x - 80.0f * s);
    const float height = 326.0f * s;
    const ImVec2 min((display.x - width) * 0.5f, (display.y - height) * 0.5f);
    const ImVec2 max(min.x + width, min.y + height);
    Ps5::RoundRect(dl, min, max, 18.0f * s, IM_COL32(13, 18, 28, static_cast<int>(252.0f * a)));
    Ps5::RoundRectOutline(dl, min, max, 18.0f * s,
        IM_COL32(255, 255, 255, static_cast<int>(34.0f * a)), 1.0f);

    Ps5::Text(dl, fonts_.semibold, 17.0f * s, ImVec2(min.x + 28.0f * s, min.y + 24.0f * s),
        IM_COL32(245, 249, 255, static_cast<int>(250.0f * a)), "Power Options");
    Ps5::Text(dl, fonts_.regular, 9.5f * s, ImVec2(min.x + 28.0f * s, min.y + 48.0f * s),
        IM_COL32(135, 148, 168, static_cast<int>(215.0f * a)),
        std::string("LayraPS5  ") + kVersion);

    const auto rows = PowerMenuRows();
    SyncOverlayFocus(rows);

    float rowY = min.y + 82.0f * s;
    int activated = -1;
    for (size_t i = 0; i < rows.size(); ++i) {
        const MenuRow& row = rows[i];
        const ImVec2 rowMin(min.x + 14.0f * s, rowY);
        const ImVec2 rowMax(max.x - 14.0f * s, rowY + 62.0f * s);
        const bool hovered = row.enabled && ImGui::IsMouseHoveringRect(rowMin, rowMax);
        if (hovered) {
            overlayFocus_ = static_cast<int>(i);
            overlayFocusAction_ = row.action;
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        }
        const bool focused = static_cast<int>(i) == overlayFocus_;
        const bool highlighted = row.enabled && (hovered || focused);
        if (highlighted) {
            Ps5::RoundRect(dl, rowMin, rowMax, 10.0f * s,
                IM_COL32(255, 255, 255, static_cast<int>(18.0f * a)));
            Ps5::RoundRectOutline(dl, rowMin, rowMax, 10.0f * s,
                IM_COL32(255, 255, 255, static_cast<int>(44.0f * a)), 1.0f);
        }
        const ImU32 color = row.enabled
            ? IM_COL32(240, 245, 252, static_cast<int>(245.0f * a))
            : IM_COL32(110, 122, 140, static_cast<int>(190.0f * a));
        row.icon(dl, ImVec2(rowMin.x + 28.0f * s, rowY + 31.0f * s), 20.0f * s,
            color, 1.4f * s);
        Ps5::Text(dl, fonts_.semibold, 12.5f * s, ImVec2(rowMin.x + 58.0f * s, rowY + 12.0f * s),
            color, row.label);
        Ps5::Text(dl, fonts_.regular, 9.0f * s, ImVec2(rowMin.x + 58.0f * s, rowY + 33.0f * s),
            row.enabled ? IM_COL32(140, 153, 172, static_cast<int>(215.0f * a))
                        : IM_COL32(100, 112, 130, static_cast<int>(180.0f * a)),
            row.sub ? row.sub : "");
        if (hovered && ImGui::IsMouseClicked(0)) activated = row.action;
        rowY += 66.0f * s;
    }

    Ps5::TextCenteredX(dl, fonts_.regular, 9.0f * s, (min.x + max.x) * 0.5f,
        max.y - 24.0f * s, IM_COL32(105, 118, 138, static_cast<int>(200.0f * a)),
        "Arrows  Navigate   •   Enter  Select   •   Esc  Close");

    if (activated >= 0) {
        ActivatePowerAction(activated);
        return;
    }
    if (ImGui::IsMouseClicked(0) &&
        !ImGui::IsMouseHoveringRect(min, max)) {
        CloseOverlay();
    }
}

void MainWindow::RenderNotifications(ImDrawList* dl) {
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float s = UiScale();
    const float a = Clamp01(overlayAnim_);
    if (a <= 0.001f) return;

    const auto entries = Logging::Log::Instance().Tail(8);
    const float panelWidth = (std::min)(390.0f * s, display.x - 60.0f * s);
    const float rowHeight = 46.0f * s;
    const float rowsHeight = (std::max)(1.0f, static_cast<float>(entries.size())) * rowHeight;
    const float panelHeight = 58.0f * s + rowsHeight + 54.0f * s;
    const ImVec2 min(display.x - panelWidth - 26.0f * s, 80.0f * s);
    const ImVec2 max(min.x + panelWidth, min.y + panelHeight);

    Ps5::RoundRect(dl, min, max, 16.0f * s, IM_COL32(12, 17, 27, static_cast<int>(250.0f * a)));
    Ps5::RoundRectOutline(dl, min, max, 16.0f * s,
        IM_COL32(255, 255, 255, static_cast<int>(32.0f * a)), 1.0f);

    Ps5::Text(dl, fonts_.semibold, 13.0f * s, ImVec2(min.x + 20.0f * s, min.y + 18.0f * s),
        IM_COL32(245, 249, 255, static_cast<int>(245.0f * a)), "Notifications");
    const float consoleMinX = max.x - 96.0f * s;
    const ImVec2 consoleMin(consoleMinX, min.y + 14.0f * s);
    const bool consoleHovered = ImGui::IsMouseHoveringRect(consoleMin,
        ImVec2(consoleMin.x + 76.0f * s, consoleMin.y + 24.0f * s));
    Ps5::RoundRect(dl, consoleMin,
        ImVec2(consoleMin.x + 76.0f * s, consoleMin.y + 24.0f * s), 12.0f * s,
        consoleHovered ? IM_COL32(255, 255, 255, static_cast<int>(28.0f * a))
                       : IM_COL32(255, 255, 255, static_cast<int>(12.0f * a)));
    Ps5::TextCenteredX(dl, fonts_.regular, 9.0f * s, consoleMin.x + 38.0f * s,
        consoleMin.y + 6.0f * s, IM_COL32(190, 202, 220, static_cast<int>(235.0f * a)), "Console");
    if (consoleHovered && ImGui::IsMouseClicked(0)) {
        CloseOverlay();
        showConsole_ = true;
        return;
    }

    float rowY = min.y + 58.0f * s;
    if (entries.empty()) {
        Ps5::TextCenteredX(dl, fonts_.regular, 11.0f * s, (min.x + max.x) * 0.5f,
            rowY + 22.0f * s, IM_COL32(140, 153, 172, static_cast<int>(220.0f * a)),
            "Nothing new");
    } else {
        bool openConsole = false;
        for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
            const Logging::LogEntry& entry = *it;
            const ImVec2 rowMin(min.x + 8.0f * s, rowY);
            const ImVec2 rowMax(max.x - 8.0f * s, rowY + rowHeight - 4.0f * s);
            const bool hovered = ImGui::IsMouseHoveringRect(rowMin, rowMax);
            if (hovered) {
                Ps5::RoundRect(dl, rowMin, rowMax, 8.0f * s,
                    IM_COL32(255, 255, 255, static_cast<int>(16.0f * a)));
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                if (ImGui::IsMouseClicked(0)) openConsole = true;
            }
            dl->AddCircleFilled(ImVec2(rowMin.x + 12.0f * s, rowY + 16.0f * s), 3.0f * s,
                Ps5::WithAlpha(LevelColor(entry.level), a), 8);
            Ps5::Text(dl, fonts_.semibold, 9.0f * s, ImVec2(rowMin.x + 24.0f * s, rowY + 8.0f * s),
                Ps5::WithAlpha(LevelColor(entry.level), a), entry.category);
            Ps5::TextRight(dl, fonts_.regular, 8.5f * s, rowMax.x - 4.0f * s, rowY + 8.0f * s,
                IM_COL32(110, 123, 143, static_cast<int>(210.0f * a)), entry.timestamp);
            Ps5::Text(dl, fonts_.regular, 10.0f * s, ImVec2(rowMin.x + 24.0f * s, rowY + 23.0f * s),
                IM_COL32(205, 214, 228, static_cast<int>(235.0f * a)),
                Ps5::Ellipsize(fonts_.regular, 10.0f * s, entry.message,
                    panelWidth - 52.0f * s));
            rowY += rowHeight;
        }
        if (openConsole) {
            CloseOverlay();
            showConsole_ = true;
            return;
        }
    }

    Ps5::Text(dl, fonts_.regular, 8.5f * s, ImVec2(min.x + 20.0f * s,
        max.y - 28.0f * s), IM_COL32(105, 118, 138, static_cast<int>(200.0f * a)),
        "Enter  Open console   •   Esc  Close");

    if (ImGui::IsMouseClicked(0) && !ImGui::IsMouseHoveringRect(min, max)) {
        CloseOverlay();
    }
}

void MainWindow::RenderGameOptions(ImDrawList* dl) {
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float s = UiScale();
    const float a = Clamp01(overlayAnim_);
    if (a <= 0.001f) return;

    if (optionsGameIndex_ < 0 || optionsGameIndex_ >= static_cast<int>(games_.size())) {
        CloseOverlay();
        return;
    }
    const GameEntry& game = games_[static_cast<size_t>(optionsGameIndex_)];

    const auto rows = GameOptionRows();
    if (rows.empty()) {
        CloseOverlay();
        return;
    }
    SyncOverlayFocus(rows);

    const float width = (std::min)(340.0f * s, display.x - 40.0f * s);
    const float headerHeight = 74.0f * s;
    const float rowHeight = 40.0f * s;
    const float height = headerHeight + static_cast<float>(rows.size()) * rowHeight + 34.0f * s;
    float x = optionsAnchorMin_.x;
    if (x + width > display.x - 20.0f * s) x = display.x - width - 20.0f * s;
    x = (std::max)(20.0f * s, x);
    float yPos = optionsAnchorMax_.y + 8.0f * s;
    if (yPos + height > display.y - 20.0f * s) {
        yPos = optionsAnchorMin_.y - height - 8.0f * s;
    }
    const ImVec2 min(x, yPos);
    const ImVec2 max(x + width, yPos + height);

    dl->AddRectFilled(ImVec2(0.0f, 0.0f), display,
        IM_COL32(0, 0, 0, static_cast<int>(120.0f * a)));
    Ps5::RoundRect(dl, min, max, 14.0f * s, IM_COL32(14, 19, 30, static_cast<int>(252.0f * a)));
    Ps5::RoundRectOutline(dl, min, max, 14.0f * s,
        IM_COL32(255, 255, 255, static_cast<int>(40.0f * a)), 1.0f);

    const std::string title = game.title.empty() ? game.titleId : game.title;
    Ps5::Text(dl, fonts_.semibold, 12.0f * s, ImVec2(min.x + 20.0f * s, min.y + 16.0f * s),
        IM_COL32(245, 249, 255, static_cast<int>(245.0f * a)),
        Ps5::Ellipsize(fonts_.semibold, 12.0f * s, title, width - 40.0f * s));
    Ps5::Text(dl, fonts_.regular, 9.0f * s, ImVec2(min.x + 20.0f * s, min.y + 38.0f * s),
        IM_COL32(135, 148, 168, static_cast<int>(215.0f * a)),
        game.titleId.empty() ? "PlayStation 5 application" : game.titleId);

    float rowY = min.y + headerHeight;
    int activated = -1;
    for (size_t i = 0; i < rows.size(); ++i) {
        const MenuRow& row = rows[i];
        const ImVec2 rowMin(min.x + 8.0f * s, rowY);
        const ImVec2 rowMax(max.x - 8.0f * s, rowY + rowHeight - 2.0f * s);
        const bool hovered = row.enabled && ImGui::IsMouseHoveringRect(rowMin, rowMax);
        if (hovered) {
            overlayFocus_ = static_cast<int>(i);
            overlayFocusAction_ = row.action;
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        }
        const bool focused = static_cast<int>(i) == overlayFocus_;
        const bool highlighted = row.enabled && (hovered || focused);
        if (highlighted) {
            Ps5::RoundRect(dl, rowMin, rowMax, 8.0f * s,
                IM_COL32(255, 255, 255, static_cast<int>(18.0f * a)));
            Ps5::RoundRectOutline(dl, rowMin, rowMax, 8.0f * s,
                IM_COL32(255, 255, 255, static_cast<int>(40.0f * a)), 1.0f);
        }
        const ImU32 color = row.enabled
            ? IM_COL32(230, 238, 248, static_cast<int>(240.0f * a))
            : IM_COL32(105, 118, 138, static_cast<int>(180.0f * a));
        row.icon(dl, ImVec2(rowMin.x + 18.0f * s, rowY + rowHeight * 0.5f - 1.0f * s),
            15.0f * s, color, 1.3f * s);
        Ps5::Text(dl, fonts_.regular, 11.0f * s, ImVec2(rowMin.x + 38.0f * s, rowY + 9.0f * s),
            color, row.label);
        if (hovered && ImGui::IsMouseClicked(0)) activated = row.action;
        rowY += rowHeight;
    }

    Ps5::TextCenteredX(dl, fonts_.regular, 8.5f * s, (min.x + max.x) * 0.5f,
        max.y - 20.0f * s, IM_COL32(105, 118, 138, static_cast<int>(200.0f * a)),
        "Arrows  Navigate   •   Enter  Select   •   Esc  Close");

    if (activated >= 0) {
        ActivateGameOption(activated);
        return;
    }

    if (ImGui::IsMouseClicked(0) && !ImGui::IsMouseHoveringRect(min, max)) {
        CloseOverlay();
    }
}

void MainWindow::RenderError(ImDrawList* dl) {
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float s = UiScale();
    const float a = Clamp01(overlayAnim_);
    if (a <= 0.001f) return;

    const float width = (std::min)(640.0f * s, display.x - 80.0f * s);
    const float contentWidth = width - 56.0f * s;
    std::string detail = errorDetail_.empty()
        ? std::string("The application stopped before it could present a frame.")
        : errorDetail_;
    std::replace(detail.begin(), detail.end(), '\n', ' ');
    const auto lines = Ps5::Wrap(fonts_.regular, 10.5f * s, detail, contentWidth);
    const float height = 218.0f * s + static_cast<float>(lines.size()) * 17.0f * s;
    const ImVec2 min((display.x - width) * 0.5f, (display.y - height) * 0.5f);
    const ImVec2 max(min.x + width, min.y + height);

    dl->AddRectFilled(ImVec2(0.0f, 0.0f), display,
        IM_COL32(0, 0, 0, static_cast<int>(218.0f * a)));
    Ps5::RoundRect(dl, min, max, 18.0f * s, IM_COL32(13, 18, 28, static_cast<int>(252.0f * a)));
    Ps5::RoundRectOutline(dl, min, max, 18.0f * s,
        IM_COL32(255, 255, 255, static_cast<int>(34.0f * a)), 1.0f);
    Ps5::RoundRect(dl, ImVec2(min.x + 24.0f * s, min.y + 24.0f * s),
        ImVec2(min.x + 46.0f * s, min.y + 46.0f * s), 11.0f * s,
        IM_COL32(168, 62, 72, static_cast<int>(235.0f * a)));
    Ps5::TextCenteredX(dl, fonts_.semibold, 14.0f * s, min.x + 35.0f * s, min.y + 28.0f * s,
        IM_COL32(255, 245, 246, static_cast<int>(250.0f * a)), "!");

    Ps5::Text(dl, fonts_.semibold, 17.0f * s, ImVec2(min.x + 60.0f * s, min.y + 24.0f * s),
        IM_COL32(246, 249, 255, static_cast<int>(250.0f * a)),
        errorTitle_.empty() ? "Something went wrong" : errorTitle_);
    Ps5::Text(dl, fonts_.regular, 9.0f * s, ImVec2(min.x + 24.0f * s, min.y + 62.0f * s),
        IM_COL32(135, 148, 168, static_cast<int>(210.0f * a)), "LayraPS5  •  execution error");

    float lineY = min.y + 86.0f * s;
    for (const std::string& line : lines) {
        Ps5::Text(dl, fonts_.regular, 10.5f * s, ImVec2(min.x + 24.0f * s, lineY),
            IM_COL32(175, 187, 204, static_cast<int>(235.0f * a)), line);
        lineY += 17.0f * s;
    }

    const float buttonY = max.y - 62.0f * s;
    if (PillButton("##error_console", ImVec2(max.x - 276.0f * s, buttonY),
            ImVec2(140.0f * s, 40.0f * s), "Open console", false, true, false)) {
        CloseOverlay();
        showConsole_ = true;
        return;
    }
    if (PillButton("##error_ok", ImVec2(max.x - 124.0f * s, buttonY),
            ImVec2(100.0f * s, 40.0f * s), "OK", true, true, false)) {
        CloseOverlay();
        if (screen_ == Screen::Game) SetScreen(Screen::Home);
    }
}

void MainWindow::RenderToast(ImDrawList* dl) {
    const float remaining = toastUntil_ - uiTime_;
    if (remaining <= 0.0f || toastText_.empty()) return;
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float s = UiScale();
    const float alpha = Clamp01(remaining / 0.35f);
    const float width = Ps5::Measure(fonts_.regular, 10.5f * s, toastText_).x + 44.0f * s;
    const float height = 34.0f * s;
    const ImVec2 min(display.x * 0.5f - width * 0.5f, display.y - 82.0f * s);
    Ps5::RoundRect(dl, min, ImVec2(min.x + width, min.y + height), height * 0.5f,
        IM_COL32(12, 17, 27, static_cast<int>(235.0f * alpha)));
    Ps5::RoundRectOutline(dl, min, ImVec2(min.x + width, min.y + height), height * 0.5f,
        IM_COL32(255, 255, 255, static_cast<int>(36.0f * alpha)), 1.0f);
    Ps5::TextCenteredX(dl, fonts_.regular, 10.5f * s, display.x * 0.5f,
        min.y + 10.0f * s, IM_COL32(232, 239, 248, static_cast<int>(245.0f * alpha)),
        toastText_);
}

void MainWindow::RenderShutdown(ImDrawList* dl) {
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float s = UiScale();
    dl->AddRectFilled(ImVec2(0.0f, 0.0f), display, IM_COL32(0, 0, 0, 235));
    Ps5::Spinner(dl, ImVec2(display.x * 0.5f, display.y * 0.45f), 18.0f * s,
        IM_COL32(255, 255, 255, 235), uiTime_, 2.2f * s);
    Ps5::TextCenteredX(dl, fonts_.light, 20.0f * s, display.x * 0.5f, display.y * 0.51f,
        Ps5::Theme::Text, "Turning off LayraPS5");
    Ps5::TextCenteredX(dl, fonts_.regular, 10.0f * s, display.x * 0.5f, display.y * 0.55f,
        IM_COL32(140, 153, 172, 220),
        shutdownBlocked_ ? "Waiting for the application to stop..." : "Please wait");
}

// ---------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------

void MainWindow::HandleInput() {
    ImGuiIO& io = ImGui::GetIO();
    if (ImGui::IsKeyPressed(ImGuiKey_F11, false)) {
        ToggleFullscreen();
    }
    if (ImGui::IsKeyPressed(ImGuiKey_F12, false) && !closeRequested_) {
        showConsole_ = !showConsole_;
        if (showConsole_) {
            overlay_ = Overlay::None;
            consoleAutoScroll_ = true;
        }
    }
    if (closeRequested_) return;

    if (screen_ == Screen::Welcome) {
        // Function keys are handled above, so F11/F12 must not double as
        // "continue" and skip the start-up sequence.
        if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow, false) ||
            ImGui::IsKeyPressed(ImGuiKey_A, false)) {
            SelectProfile(-1);
        }
        if (ImGui::IsKeyPressed(ImGuiKey_RightArrow, false) ||
            ImGui::IsKeyPressed(ImGuiKey_D, false)) {
            SelectProfile(1);
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Enter, false) ||
            ImGui::IsKeyPressed(ImGuiKey_Space, false) ||
            ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
            Confirm();
        }
        return;
    }
    if (screen_ == Screen::Boot || screen_ == Screen::HealthWarning) {
        const bool advance = ImGui::IsKeyPressed(ImGuiKey_Enter, false) ||
            ImGui::IsKeyPressed(ImGuiKey_Space, false) ||
            ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
            ImGui::IsMouseClicked(0);
        if (advance) {
            if (screen_ == Screen::Boot) SetScreen(Screen::HealthWarning);
            else SetScreen(Screen::Welcome);
        }
        return;
    }

    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        Back();
        return;
    }
    if (io.WantTextInput) return;

    if (screen_ == Screen::Home && ImGui::IsKeyPressed(ImGuiKey_O, false)) {
        OpenFocusedGameOptions();
        return;
    }

    if (ImGui::IsKeyPressed(ImGuiKey_Tab, false)) {
        if (overlay_ == Overlay::ControlCenter) CloseOverlay();
        else if (showConsole_) showConsole_ = false;
        else OpenControlCenter();
        return;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Enter, false) ||
        ImGui::IsKeyPressed(ImGuiKey_Space, false)) {
        Confirm();
        return;
    }

    if (overlay_ != Overlay::None) {
        if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow) || ImGui::IsKeyPressed(ImGuiKey_UpArrow)) {
            Navigate(-1);
        }
        if (ImGui::IsKeyPressed(ImGuiKey_RightArrow) || ImGui::IsKeyPressed(ImGuiKey_DownArrow)) {
            Navigate(1);
        }
        return;
    }
    if (showConsole_) return;
    if (screen_ == Screen::Settings) {
        if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) Navigate(-1);
        if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) Navigate(1);
        if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) ChangeSettingsPage(-1);
        if (ImGui::IsKeyPressed(ImGuiKey_RightArrow)) ChangeSettingsPage(1);
    } else {
        if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) Navigate(-1);
        if (ImGui::IsKeyPressed(ImGuiKey_RightArrow)) Navigate(1);
        if (screen_ == Screen::Library) {
            if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) Navigate(-libraryColumns_);
            if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) Navigate(libraryColumns_);
        } else if (screen_ == Screen::Home) {
            if (io.MouseWheel > 0.15f) Navigate(-1);
            if (io.MouseWheel < -0.15f) Navigate(1);
        }
    }
}

void MainWindow::HandleGamepadEvent(const SDL_Event& event) {
    if (event.type == SDL_EVENT_GAMEPAD_ADDED) {
        if (!gamepad_) {
            gamepad_ = SDL_OpenGamepad(event.gdevice.which);
            if (gamepad_) {
                LOG_INFO("GUI", std::string("Gamepad connected: ") + SDL_GetGamepadName(gamepad_));
                if (runtime_ && runtime_->GetPadService()) {
                    std::string error;
                    runtime_->GetPadService()->SetConnected(0, true, error);
                }
            }
        }
        return;
    }
    if (event.type == SDL_EVENT_GAMEPAD_REMOVED) {
        if (gamepad_ && SDL_GetGamepadID(gamepad_) == event.gdevice.which) {
            CloseGamepad();
        }
        return;
    }
    if (event.type != SDL_EVENT_GAMEPAD_BUTTON_DOWN || !gamepad_) return;
    if (event.gbutton.which != SDL_GetGamepadID(gamepad_)) return;
    if (closeRequested_) return;

    // While a text field owns the keyboard, the controller must not move the
    // settings highlight (or page) behind it. East still backs out and Start
    // still opens the control centre.
    const bool textInput = ImGui::GetIO().WantTextInput;

    switch (event.gbutton.button) {
        case SDL_GAMEPAD_BUTTON_SOUTH:
            if (!textInput) Confirm();
            break;
        case SDL_GAMEPAD_BUTTON_EAST:
            Back();
            break;
        case SDL_GAMEPAD_BUTTON_WEST:
            if (!textInput && screen_ == Screen::Home && overlay_ == Overlay::None &&
                !showConsole_) {
                OpenFocusedGameOptions();
            }
            break;
        case SDL_GAMEPAD_BUTTON_DPAD_LEFT:
            if (showConsole_ || textInput) break;
            if (screen_ == Screen::Welcome) SelectProfile(-1);
            else if (overlay_ != Overlay::None) Navigate(-1);
            else if (screen_ == Screen::Settings) ChangeSettingsPage(-1);
            else Navigate(-1);
            break;
        case SDL_GAMEPAD_BUTTON_DPAD_RIGHT:
            if (showConsole_ || textInput) break;
            if (screen_ == Screen::Welcome) SelectProfile(1);
            else if (overlay_ != Overlay::None) Navigate(1);
            else if (screen_ == Screen::Settings) ChangeSettingsPage(1);
            else Navigate(1);
            break;
        case SDL_GAMEPAD_BUTTON_DPAD_UP:
            if (showConsole_ || textInput) break;
            if (overlay_ != Overlay::None) Navigate(-1);
            else if (screen_ == Screen::Library) Navigate(-libraryColumns_);
            else if (screen_ == Screen::Settings) Navigate(-1);
            break;
        case SDL_GAMEPAD_BUTTON_DPAD_DOWN:
            if (showConsole_ || textInput) break;
            if (overlay_ != Overlay::None) Navigate(1);
            else if (screen_ == Screen::Library) Navigate(libraryColumns_);
            else if (screen_ == Screen::Settings) Navigate(1);
            break;
        case SDL_GAMEPAD_BUTTON_START:
        case SDL_GAMEPAD_BUTTON_GUIDE:
            if (screen_ != Screen::Boot && screen_ != Screen::HealthWarning &&
                screen_ != Screen::Welcome) {
                if (overlay_ == Overlay::ControlCenter) CloseOverlay();
                else OpenControlCenter();
            }
            break;
        default:
            break;
    }
}

void MainWindow::Confirm() {
    if (closeRequested_) return;
    if (screen_ == Screen::Boot) {
        SetScreen(Screen::HealthWarning);
        return;
    }
    if (screen_ == Screen::HealthWarning) {
        SetScreen(Screen::Welcome);
        return;
    }
    if (screen_ == Screen::Welcome) {
        activeProfile_ = welcomeProfile_;
        SaveProfileState();
        LOG_INFO("GUI", "Signed in as " + profiles_[static_cast<size_t>(activeProfile_)].name + ".");
        SetScreen(Screen::Home);
        return;
    }
    if (overlay_ == Overlay::ControlCenter) {
        const auto rows = ControlCenterRows();
        if (!rows.empty()) {
            SyncOverlayFocus(rows);
            ActivateControlCard(rows[static_cast<size_t>(overlayFocus_)].action);
        }
        return;
    }
    if (overlay_ == Overlay::PowerMenu) {
        const auto rows = PowerMenuRows();
        if (!rows.empty()) {
            SyncOverlayFocus(rows);
            const MenuRow& row = rows[static_cast<size_t>(overlayFocus_)];
            if (row.enabled) ActivatePowerAction(row.action);
        }
        return;
    }
    if (overlay_ == Overlay::GameOptions) {
        const auto rows = GameOptionRows();
        if (!rows.empty()) {
            SyncOverlayFocus(rows);
            const MenuRow& row = rows[static_cast<size_t>(overlayFocus_)];
            if (row.enabled) ActivateGameOption(row.action);
        }
        return;
    }
    if (overlay_ == Overlay::Notifications) {
        CloseOverlay();
        showConsole_ = true;
        return;
    }
    if (overlay_ == Overlay::Error) {
        CloseOverlay();
        if (screen_ == Screen::Game) SetScreen(Screen::Home);
        return;
    }
    if (showConsole_) return;
    if (screen_ == Screen::Home || screen_ == Screen::Library) {
        ActivateFocused();
    } else if (screen_ == Screen::Settings) {
        ActivateSetting();
    }
}

void MainWindow::Back() {
    if (closeRequested_) return;
    if (overlay_ != Overlay::None) {
        CloseOverlay();
        return;
    }
    if (showConsole_) {
        showConsole_ = false;
        return;
    }
    if (screen_ == Screen::Boot) {
        SetScreen(Screen::HealthWarning);
        return;
    }
    if (screen_ == Screen::HealthWarning) {
        SetScreen(Screen::Welcome);
        return;
    }
    if (screen_ == Screen::Welcome) {
        return;
    }
    if (screen_ == Screen::Library || screen_ == Screen::Settings) {
        SetScreen(Screen::Home);
        return;
    }
    if (screen_ == Screen::Game) {
        OpenControlCenter();
    }
}

void MainWindow::Navigate(int delta) {
    if (closeRequested_) return;
    if (overlay_ != Overlay::None) {
        std::vector<MenuRow> rows;
        switch (overlay_) {
            case Overlay::ControlCenter: rows = ControlCenterRows(); break;
            case Overlay::PowerMenu:     rows = PowerMenuRows(); break;
            case Overlay::GameOptions:   rows = GameOptionRows(); break;
            default: return;
        }
        if (rows.empty()) return;
        const int size = static_cast<int>(rows.size());
        SyncOverlayFocus(rows);
        for (int step = 0; step < size; ++step) {
            overlayFocus_ = (overlayFocus_ + delta + size) % size;
            if (rows[static_cast<size_t>(overlayFocus_)].enabled) break;
        }
        overlayFocusAction_ = rows[static_cast<size_t>(overlayFocus_)].action;
        return;
    }
    if (showConsole_) return;
    if (screen_ == Screen::Home) {
        focusedItem_ = std::clamp(focusedItem_ + delta, 0, CarouselItemCount() - 1);
    } else if (screen_ == Screen::Library && !libraryVisible_.empty()) {
        libraryFocus_ = std::clamp(libraryFocus_ + delta, 0,
            static_cast<int>(libraryVisible_.size()) - 1);
        libraryFocusMoved_ = true;
    } else if (screen_ == Screen::Settings) {
        const int count = SettingsItemCount();
        if (count > 0) {
            settingsFocus_ = std::clamp(settingsFocus_ + delta, 0, count - 1);
        }
    }
}

void MainWindow::ActivateFocused() {
    if (closeRequested_) return;
    if (overlay_ != Overlay::None || showConsole_) return;
    if (screen_ == Screen::Home) {
        if (focusedItem_ >= static_cast<int>(games_.size())) {
            SetScreen(Screen::Library);
            return;
        }
        if (focusedItem_ < 0) return;
        const GameEntry& game = games_[static_cast<size_t>(focusedItem_)];
        if (IsRuntimeActive() && activeGamePath_ == game.ebootPath) {
            SetScreen(Screen::Game);
            return;
        }
        LaunchGame(game.ebootPath);
    } else if (screen_ == Screen::Library) {
        if (libraryVisible_.empty()) return;
        const int visible = std::clamp(libraryFocus_, 0,
            static_cast<int>(libraryVisible_.size()) - 1);
        const int index = libraryVisible_[static_cast<size_t>(visible)];
        if (index < 0 || index >= static_cast<int>(games_.size())) return;
        LaunchGame(games_[static_cast<size_t>(index)].ebootPath);
    }
}

void MainWindow::OpenFocusedGameOptions() {
    if (closeRequested_ || screen_ != Screen::Home || overlay_ != Overlay::None ||
        showConsole_) {
        return;
    }
    if (focusedItem_ < 0 || focusedItem_ >= static_cast<int>(games_.size())) return;
    const float s = UiScale();
    optionsGameIndex_ = focusedItem_;
    optionsAnchorMin_ = ImVec2((84.0f + 156.0f) * s, 195.0f * s);
    optionsAnchorMax_ = ImVec2(optionsAnchorMin_.x + 52.0f * s,
        optionsAnchorMin_.y + 43.0f * s);
    OpenOverlay(Overlay::GameOptions);
}

void MainWindow::OpenOverlay(Overlay overlay) {
    if (closeRequested_) return;
    overlay_ = overlay;
    overlayAnim_ = 0.0f;
    // Cancel is the safe default in the power menu; every other menu focuses
    // its first action. SyncOverlayFocus() resolves this to a row index and
    // skips a disabled Launch row when another title is running.
    overlayFocus_ = 0;
    overlayFocusAction_ = overlay == Overlay::PowerMenu ? 2 : 0;
    if (overlay != Overlay::None) {
        showConsole_ = false;
    }
}

void MainWindow::CloseOverlay() {
    overlay_ = Overlay::None;
}

void MainWindow::OpenControlCenter() {
    if (screen_ == Screen::Boot || screen_ == Screen::HealthWarning ||
        screen_ == Screen::Welcome) {
        return;
    }
    OpenOverlay(Overlay::ControlCenter);
}

std::vector<MainWindow::MenuRow> MainWindow::ControlCenterRows() const {
    std::vector<MenuRow> rows;
    rows.push_back({ "Home", nullptr, Ps5::IconHome, 0, true });
    if (IsRuntimeActive() && screen_ != Screen::Game) {
        rows.push_back({ "Resume", nullptr, IconPlayGlyph, 1, true });
    }
    rows.push_back({ "Library", nullptr, Ps5::IconLibrary, 2, true });
    rows.push_back({ "Settings", nullptr, Ps5::IconGear, 3, true });
    rows.push_back({ "Console", nullptr, Ps5::IconTerminal, 4, true });
    if (IsRuntimeActive()) {
        rows.push_back({ "Close Game", nullptr, Ps5::IconClose, 5, true });
    }
    rows.push_back({ "Notifications", nullptr, Ps5::IconBell, 6, true });
    rows.push_back({ "Power", nullptr, Ps5::IconPower, 7, true });
    return rows;
}

std::vector<MainWindow::MenuRow> MainWindow::PowerMenuRows() const {
    const bool restartEnabled = !IsRuntimeActive();
    return {
        { "Turn Off", "Close the emulator and return to the desktop", Ps5::IconPower, 0, true },
        { "Restart", restartEnabled ? "Return to the start-up screen"
                                    : "Close the running application first",
          Ps5::IconRestart, 1, restartEnabled },
        { "Cancel", "Stay where you are", Ps5::IconClose, 2, true },
    };
}

std::vector<MainWindow::MenuRow> MainWindow::GameOptionRows() const {
    std::vector<MenuRow> rows;
    if (optionsGameIndex_ < 0 || optionsGameIndex_ >= static_cast<int>(games_.size())) {
        return rows;
    }
    const GameEntry& game = games_[static_cast<size_t>(optionsGameIndex_)];
    const bool runningThis = IsRuntimeActive() && activeGamePath_ == game.ebootPath;
    const bool otherRunning = IsRuntimeActive() && !runningThis;
    rows.push_back({ runningThis ? "Resume application" : "Launch application", nullptr,
        IconPlayGlyph, runningThis ? 3 : 0, !otherRunning });
    rows.push_back({ "Open game library", nullptr, Ps5::IconLibrary, 1, true });
    if (!game.titleId.empty()) {
        rows.push_back({ "Copy title ID", nullptr, Ps5::IconInfo, 4, true });
    }
    rows.push_back({ "Cancel", nullptr, Ps5::IconClose, 2, true });
    return rows;
}

void MainWindow::SyncOverlayFocus(const std::vector<MenuRow>& rows) {
    if (rows.empty()) {
        overlayFocus_ = 0;
        overlayFocusAction_ = -1;
        return;
    }
    // Focus follows the action, not the index: Resume and Close Game disappear
    // from the control centre when the runtime stops, and an index-only focus
    // would silently slide onto a different card.
    for (size_t i = 0; i < rows.size(); ++i) {
        if (rows[i].enabled && rows[i].action == overlayFocusAction_) {
            overlayFocus_ = static_cast<int>(i);
            return;
        }
    }
    for (size_t i = 0; i < rows.size(); ++i) {
        if (rows[i].enabled) {
            overlayFocus_ = static_cast<int>(i);
            overlayFocusAction_ = rows[i].action;
            return;
        }
    }
    overlayFocus_ = 0;
    overlayFocusAction_ = rows[0].action;
}

void MainWindow::ActivateControlCard(int action) {
    CloseOverlay();
    switch (action) {
        case 0: SetScreen(Screen::Home); break;
        case 1: SetScreen(Screen::Game); break;
        case 2: SetScreen(Screen::Library); break;
        case 3: SetScreen(Screen::Settings); break;
        case 4: showConsole_ = true; break;
        case 5:
            if (executionTask_) {
                executionTask_->RequestStop();
                closingGame_ = true;
                LOG_WARNING("GUI", "Close requested from the control centre.");
            }
            break;
        case 6: OpenOverlay(Overlay::Notifications); break;
        case 7: OpenOverlay(Overlay::PowerMenu); break;
        default: break;
    }
}

void MainWindow::ActivatePowerAction(int action) {
    CloseOverlay();
    switch (action) {
        case 0: RequestApplicationClose(); break;
        case 1: RestartConsole(); break;
        case 2: break;
        default: break;
    }
}

void MainWindow::ActivateGameOption(int action) {
    if (optionsGameIndex_ < 0 || optionsGameIndex_ >= static_cast<int>(games_.size())) {
        CloseOverlay();
        return;
    }
    const std::string path = games_[static_cast<size_t>(optionsGameIndex_)].ebootPath;
    const std::string titleId = games_[static_cast<size_t>(optionsGameIndex_)].titleId;
    CloseOverlay();
    switch (action) {
        case 0: LaunchGame(path); break;
        case 1: SetScreen(Screen::Library); break;
        case 2: break;
        case 3: SetScreen(Screen::Game); break;
        case 4:
            if (!titleId.empty() && SDL_SetClipboardText(titleId.c_str())) {
                Toast("Title ID copied");
            }
            break;
        default: break;
    }
}

int MainWindow::SettingsItemCount() const {
    switch (settingsPage_) {
        case SettingsPage::System:  return 3;
        case SettingsPage::Display: return 1;
        case SettingsPage::Library: return 5;
        case SettingsPage::About:   return 0;
    }
    return 0;
}

void MainWindow::ChangeSettingsPage(int delta) {
    int page = static_cast<int>(settingsPage_) + delta;
    page = (page + 4) % 4;
    settingsPage_ = static_cast<SettingsPage>(page);
    settingsFocus_ = 0;
    focusFolderField_ = false;
}

void MainWindow::ActivateSetting() {
    const int count = SettingsItemCount();
    if (count == 0) return;
    settingsFocus_ = std::clamp(settingsFocus_, 0, count - 1);
    switch (settingsPage_) {
        case SettingsPage::System:
            if (settingsFocus_ == 0) {
                bootEnabled_ = !bootEnabled_;
            } else if (settingsFocus_ == 1) {
                consoleAutoScroll_ = true;
                showConsole_ = true;
            } else if (settingsFocus_ == 2) {
                showStats_ = !showStats_;
            }
            break;
        case SettingsPage::Display:
            ToggleFullscreen();
            break;
        case SettingsPage::Library:
            if (settingsFocus_ == 0) {
                focusFolderField_ = true;
            } else if (settingsFocus_ == 1) {
                OpenFolderDialog();
            } else if (settingsFocus_ == 2) {
                ScanForGames(scanPath_.data());
            } else if (settingsFocus_ == 3) {
                SetScreen(Screen::Library);
            } else if (settingsFocus_ == 4) {
                OpenExecutableDialog();
            }
            break;
        case SettingsPage::About:
            break;
    }
}

void MainWindow::OpenExecutableDialog() {
    static const SDL_DialogFileFilter kFilters[] = {
        { "PS5 executables", "bin;elf;self" },
        { "All files", "*" },
    };
    SDL_ShowOpenFileDialog(&MainWindow::OnOpenFileSelected, nullptr, window_,
        kFilters, static_cast<int>(sizeof(kFilters) / sizeof(kFilters[0])),
        scanPath_.data(), false);
}

void MainWindow::OpenFolderDialog() {
    SDL_ShowOpenFolderDialog(&MainWindow::OnFolderSelected, nullptr, window_,
        scanPath_[0] != '\0' ? scanPath_.data() : nullptr, false);
}

// ---------------------------------------------------------------------------
// State transitions
// ---------------------------------------------------------------------------

void MainWindow::SetScreen(Screen screen) {
    screen_ = screen;
    screenTime_ = 0.0f;
    if (screen != Screen::Game) {
        optionsGameIndex_ = -1;
    }
    if (screen == Screen::Settings) {
        settingsFocus_ = 0;
        focusFolderField_ = false;
    }
}

void MainWindow::StartBootSequence() {
    overlay_ = Overlay::None;
    overlayAnim_ = 0.0f;
    overlayFocus_ = 0;
    settingsFocus_ = 0;
    focusFolderField_ = false;
    showConsole_ = false;
    closingGame_ = false;
    focusedItem_ = 0;
    carouselScroll_ = 0.0f;
    libraryFocus_ = 0;
    libraryScroll_ = 0.0f;
    libraryVisible_.clear();
    libraryFocusMoved_ = false;
    searchText_[0] = '\0';
    SetScreen(bootEnabled_ ? Screen::Boot : Screen::Welcome);
}

void MainWindow::RestartConsole() {
    if (IsRuntimeActive()) {
        Toast("Close the running application first");
        return;
    }
    if (executionTask_) {
        if (executionTask_->IsFinished()) {
            executionTask_->Join();
            executionTask_.reset();
        } else {
            Toast("Close the running application first");
            return;
        }
    }
    ResetFrameTexture();
    Libs::VideoOut::VideoOutService::Instance().Reset();
    activeGamePath_.clear();
    activeGameTitle_.clear();
    if (window_) SDL_SetWindowTitle(window_, "LayraPS5");
    StartBootSequence();
    LOG_INFO("GUI", "Console restarted from the power menu.");
}

void MainWindow::OpenError(const std::string& title, const std::string& detail) {
    if (closeRequested_ || screen_ == Screen::Boot) return;
    errorTitle_ = title;
    errorDetail_ = detail;
    OpenOverlay(Overlay::Error);
    LOG_ERROR("GUI", title + (detail.empty() ? std::string() : (": " + detail)));
}

void MainWindow::Toast(const std::string& text) {
    toastText_ = text;
    toastUntil_ = uiTime_ + 2.6f;
}

void MainWindow::ToggleFullscreen() {
    if (!window_) return;
    fullscreen_ = !fullscreen_;
    if (!SDL_SetWindowFullscreen(window_, fullscreen_)) {
        LOG_WARNING("GUI", std::string("Could not change fullscreen state: ") + SDL_GetError());
        fullscreen_ = !fullscreen_;
        return;
    }
    LOG_INFO("GUI", fullscreen_ ? "Entered fullscreen." : "Returned to windowed mode.");
}

void MainWindow::OpenConnectedGamepads() {
    int count = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&count);
    if (!ids) return;
    for (int i = 0; i < count && !gamepad_; ++i) {
        gamepad_ = SDL_OpenGamepad(ids[i]);
    }
    SDL_free(ids);
    if (gamepad_) {
        LOG_INFO("GUI", std::string("Gamepad connected: ") + SDL_GetGamepadName(gamepad_));
        if (runtime_ && runtime_->GetPadService()) {
            std::string error;
            runtime_->GetPadService()->SetConnected(0, true, error);
        }
    }
}

void MainWindow::CloseGamepad() {
    if (!gamepad_) return;
    if (runtime_ && runtime_->GetPadService()) {
        std::string error;
        runtime_->GetPadService()->SetConnected(0, false, error);
    }
    SDL_SetGamepadLED(gamepad_, 0, 0, 0);
    touchContactActive_ = {};
    stickNavDirection_ = 0;
    stickNavNextTick_ = 0;
    SDL_CloseGamepad(gamepad_);
    gamepad_ = nullptr;
}

// ---------------------------------------------------------------------------
// Widgets
// ---------------------------------------------------------------------------

bool MainWindow::PillButton(const char* id, const ImVec2& min, const ImVec2& size,
                            const std::string& label, bool primary, bool enabled,
                            bool playGlyph, bool focused) {
    const float s = UiScale();
    bool clicked = false;
    bool hovered = false;
    bool held = false;
    if (uiInteractive_ && enabled) {
        ImGui::SetCursorScreenPos(min);
        clicked = ImGui::InvisibleButton(id, size);
        hovered = ImGui::IsItemHovered();
        held = ImGui::IsItemActive();
    }

    ImU32 background;
    ImU32 foreground;
    if (primary) {
        if (!enabled) {
            background = IM_COL32(44, 52, 67, 225);
            foreground = IM_COL32(112, 124, 142, 220);
        } else if (held) {
            background = IM_COL32(212, 221, 234, 255);
            foreground = IM_COL32(7, 9, 14, 255);
        } else if (hovered || focused) {
            background = IM_COL32(255, 255, 255, 255);
            foreground = IM_COL32(7, 9, 14, 255);
        } else {
            background = IM_COL32(237, 242, 249, 255);
            foreground = IM_COL32(8, 10, 16, 255);
        }
    } else {
        background = held ? IM_COL32(59, 71, 94, 240)
                          : ((hovered || focused) ? IM_COL32(43, 54, 73, 240)
                                                 : IM_COL32(26, 34, 48, 230));
        foreground = enabled ? Ps5::Theme::Text : IM_COL32(112, 124, 142, 220);
    }

    const ImVec2 max(min.x + size.x, min.y + size.y);
    Ps5::RoundRect(dlForWidget(), min, max, size.y * 0.5f, background);
    if (!primary) {
        Ps5::RoundRectOutline(dlForWidget(), min, max, size.y * 0.5f,
            IM_COL32(255, 255, 255, enabled ? 30 : 16), 1.0f);
    }
    if (focused && enabled) {
        Ps5::RoundRectOutline(dlForWidget(), min, max, size.y * 0.5f,
            primary ? IM_COL32(90, 175, 255, 235) : IM_COL32(255, 255, 255, 170),
            1.5f * s);
    }

    const float fontSize = 13.5f * s;
    const float textWidth = Ps5::Measure(fonts_.semibold, fontSize, label).x;
    const float glyphWidth = playGlyph ? 20.0f * s : 0.0f;
    const float totalWidth = textWidth + glyphWidth;
    const float startX = min.x + (size.x - totalWidth) * 0.5f;
    const float textY = min.y + (size.y - fontSize) * 0.5f - 1.0f * s;
    if (playGlyph) {
        Ps5::IconPlay(dlForWidget(), ImVec2(startX + 6.0f * s, min.y + size.y * 0.5f),
            10.0f * s, foreground);
    }
    Ps5::Text(dlForWidget(), fonts_.semibold, fontSize,
        ImVec2(startX + glyphWidth, textY), foreground, label);
    if (hovered && enabled) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    return clicked && enabled;
}

ImDrawList* MainWindow::dlForWidget() const {
    return ImGui::GetWindowDrawList();
}

bool MainWindow::IconButton(const char* id, const ImVec2& center, float radius, ImU32 color,
                            IconFn icon, bool interactive) {
    const float s = UiScale();
    bool clicked = false;
    bool hovered = false;
    if (interactive && uiInteractive_) {
        ImGui::SetCursorScreenPos(ImVec2(center.x - radius, center.y - radius));
        clicked = ImGui::InvisibleButton(id, ImVec2(radius * 2.0f, radius * 2.0f));
        hovered = ImGui::IsItemHovered();
        if (hovered) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        }
    }
    if (hovered) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddCircleFilled(center, radius * 0.96f, IM_COL32(255, 255, 255, 22), 24);
    }
    icon(ImGui::GetWindowDrawList(), center, radius * 1.02f,
        hovered ? Ps5::Theme::Text : color, 1.35f * s);
    return clicked;
}

bool MainWindow::SettingToggle(const char* id, const ImVec2& min, float width,
                               const std::string& label, const std::string& sub,
                               bool* value, int animationIndex, bool focused) {
    const float s = UiScale();
    const float height = 64.0f * s;
    bool clicked = false;
    bool hovered = false;
    if (uiInteractive_) {
        ImGui::SetCursorScreenPos(min);
        clicked = ImGui::InvisibleButton(id, ImVec2(width, height));
        hovered = ImGui::IsItemHovered();
        if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    }
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (hovered || focused) {
        Ps5::RoundRect(dl, min, ImVec2(min.x + width, min.y + height), 8.0f * s,
            IM_COL32(255, 255, 255, focused ? 16 : 10));
    }
    if (focused) {
        Ps5::RoundRectOutline(dl, min, ImVec2(min.x + width, min.y + height), 8.0f * s,
            IM_COL32(255, 255, 255, 70), 1.0f);
    }

    float& animation = toggleAnim_[static_cast<size_t>(animationIndex) % toggleAnim_.size()];
    const float target = *value ? 1.0f : 0.0f;
    animation += (target - animation) * (std::min)(1.0f, ImGui::GetIO().DeltaTime * 12.0f);

    Ps5::Text(dl, fonts_.regular, 13.0f * s, ImVec2(min.x + 12.0f * s, min.y + 11.0f * s),
        Ps5::Theme::Text, label);
    Ps5::Text(dl, fonts_.regular, 9.5f * s, ImVec2(min.x + 12.0f * s, min.y + 32.0f * s),
        IM_COL32(135, 148, 168, 210),
        Ps5::Ellipsize(fonts_.regular, 9.5f * s, sub, width - 100.0f * s));
    Ps5::Switch(dl, ImVec2(min.x + width - 58.0f * s, min.y + height * 0.5f - 13.0f * s),
        s, animation, (hovered || focused) ? 0.35f : 0.0f);
    dl->AddLine(ImVec2(min.x, min.y + height), ImVec2(min.x + width, min.y + height),
        IM_COL32(255, 255, 255, 12), 1.0f);

    if (clicked) {
        *value = !*value;
        return true;
    }
    return false;
}

bool MainWindow::SettingsActionRow(const char* id, const ImVec2& min, float width,
                                   const std::string& label, const std::string& sub,
                                   const std::string& action, bool enabled, bool focused) {
    const float s = UiScale();
    const float height = 64.0f * s;
    bool clicked = false;
    bool hovered = false;
    if (uiInteractive_ && enabled) {
        ImGui::SetCursorScreenPos(min);
        clicked = ImGui::InvisibleButton(id, ImVec2(width, height));
        hovered = ImGui::IsItemHovered();
        if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    }
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (hovered || focused) {
        Ps5::RoundRect(dl, min, ImVec2(min.x + width, min.y + height), 8.0f * s,
            IM_COL32(255, 255, 255, focused ? 16 : 10));
    }
    if (focused) {
        Ps5::RoundRectOutline(dl, min, ImVec2(min.x + width, min.y + height), 8.0f * s,
            IM_COL32(255, 255, 255, 70), 1.0f);
    }
    Ps5::Text(dl, fonts_.regular, 13.0f * s, ImVec2(min.x + 12.0f * s, min.y + 11.0f * s),
        enabled ? Ps5::Theme::Text : IM_COL32(115, 127, 145, 220), label);
    Ps5::Text(dl, fonts_.regular, 9.5f * s, ImVec2(min.x + 12.0f * s, min.y + 32.0f * s),
        IM_COL32(135, 148, 168, 210),
        Ps5::Ellipsize(fonts_.regular, 9.5f * s, sub, width - 170.0f * s));

    const float actionWidth = (std::max)(78.0f * s,
        Ps5::Measure(fonts_.regular, 9.0f * s, action).x + 26.0f * s);
    const ImVec2 actionMin(min.x + width - actionWidth - 6.0f * s,
        min.y + height * 0.5f - 13.0f * s);
    Ps5::RoundRect(dl, actionMin,
        ImVec2(actionMin.x + actionWidth, actionMin.y + 26.0f * s), 13.0f * s,
        (hovered || focused) ? IM_COL32(255, 255, 255, 28) : IM_COL32(255, 255, 255, 12));
    Ps5::TextCenteredX(dl, fonts_.regular, 9.0f * s, actionMin.x + actionWidth * 0.5f,
        actionMin.y + 7.0f * s,
        enabled ? IM_COL32(210, 220, 234, 240) : IM_COL32(110, 122, 140, 190), action);
    dl->AddLine(ImVec2(min.x, min.y + height), ImVec2(min.x + width, min.y + height),
        IM_COL32(255, 255, 255, 12), 1.0f);
    return clicked;
}

// ---------------------------------------------------------------------------
// Runtime integration
// ---------------------------------------------------------------------------

void MainWindow::UpdateFrameTexture() {
    auto frame = Libs::VideoOut::VideoOutService::Instance().LatestFrame();
    if (!frame || frame->pixels.empty()) {
        displayedFrame_.reset();
        return;
    }
    const size_t requiredBytes = static_cast<size_t>(frame->width) *
        static_cast<size_t>(frame->height) * 4;
    if (frame->width == 0 || frame->height == 0 || frame->pixels.size() < requiredBytes) {
        displayedFrame_.reset();
        return;
    }
    if (frame == displayedFrame_) return;
    if (!renderer_) return;

    const bool recreate = !frameTexture_ ||
        frameTextureWidth_ != frame->width ||
        frameTextureHeight_ != frame->height ||
        frameTextureBgra_ != frame->sourceIsBgra;
    if (recreate) {
        if (frameTexture_) {
            SDL_DestroyTexture(frameTexture_);
            frameTexture_ = nullptr;
        }
        const SDL_PixelFormat format = frame->sourceIsBgra
            ? SDL_PIXELFORMAT_ARGB8888 : SDL_PIXELFORMAT_ABGR8888;
        frameTexture_ = SDL_CreateTexture(renderer_, format, SDL_TEXTUREACCESS_STREAMING,
            static_cast<int>(frame->width), static_cast<int>(frame->height));
        if (!frameTexture_) {
            LOG_ERROR("GUI", std::string("Could not create a texture for the guest frame: ") +
                SDL_GetError());
            return;
        }
        SDL_SetTextureScaleMode(frameTexture_, SDL_SCALEMODE_LINEAR);
        frameTextureWidth_ = frame->width;
        frameTextureHeight_ = frame->height;
        frameTextureBgra_ = frame->sourceIsBgra;
    }

    if (!SDL_UpdateTexture(frameTexture_, nullptr, frame->pixels.data(),
            static_cast<int>(frame->width * 4))) {
        LOG_ERROR("GUI", std::string("Could not upload the guest frame: ") + SDL_GetError());
        return;
    }
    displayedFrame_ = frame;
}

void MainWindow::ResetFrameTexture() {
    displayedFrame_.reset();
    if (frameTexture_) {
        SDL_DestroyTexture(frameTexture_);
        frameTexture_ = nullptr;
    }
    frameTextureWidth_ = 0;
    frameTextureHeight_ = 0;
}

void MainWindow::PollRuntimeTask() {
    if (!executionTask_ || !executionTask_->IsFinished()) return;
    const auto result = executionTask_->Result();
    executionTask_->Join();
    executionTask_.reset();

    if (result.Succeeded()) {
        LOG_INFO("GUI", std::string(Core::Runtime::ExecutionOutcomeName(result.outcome)) +
            ": " + activeGamePath_);
    } else {
        LOG_ERROR("GUI", std::string(Core::Runtime::ExecutionOutcomeName(result.outcome)) +
            ": " + result.diagnostic);
    }

    closingGame_ = false;
    activeGamePath_.clear();
    activeGameTitle_.clear();
    ResetFrameTexture();
    if (window_) SDL_SetWindowTitle(window_, "LayraPS5");

    if (closeRequested_) {
        isRunning_ = false;
        return;
    }

    const bool cancelled = result.outcome == Core::Runtime::ExecutionOutcome::CooperativelyCancelled;
    if (!result.Succeeded() && !cancelled) {
        OpenError("This application could not be started",
            result.diagnostic.empty()
                ? Core::Runtime::ExecutionOutcomeName(result.outcome)
                : result.diagnostic);
    }
    if (screen_ == Screen::Game) {
        SetScreen(Screen::Home);
    }
}

void MainWindow::LaunchGame(const std::string& path) {
    try {
        if (!runtime_) throw std::runtime_error("Runtime is unavailable.");
        if (executionTask_ && !executionTask_->IsFinished()) {
            OpenError("An application is already running",
                "Close the running application from the control centre before starting another one.");
            return;
        }
        if (executionTask_) {
            executionTask_->Join();
            executionTask_.reset();
        }

        ResetFrameTexture();
        Libs::VideoOut::VideoOutService::Instance().Reset();

        activeGamePath_ = path;
        if (const GameEntry* entry = GameByPath(path)) {
            activeGameTitle_ = entry->title.empty() ? entry->titleId : entry->title;
            for (size_t i = 0; i < games_.size(); ++i) {
                if (games_[i].ebootPath == entry->ebootPath) {
                    focusedItem_ = static_cast<int>(i);
                    break;
                }
            }
        } else {
            activeGameTitle_ = std::filesystem::path(path).filename().string();
        }

        executionTask_ = runtime_->StartAsync(path);
        closingGame_ = false;
        gameStartTime_ = uiTime_;
        SetScreen(Screen::Game);
        CloseOverlay();
        showConsole_ = false;
        if (window_) {
            SDL_SetWindowTitle(window_, ("LayraPS5 - " + activeGameTitle_).c_str());
        }
        LOG_INFO("GUI", "Started guest execution asynchronously: " + path);
    } catch (const std::exception& e) {
        LOG_ERROR("GUI", "Failed to launch game: " + std::string(e.what()));
        OpenError("The application could not be started", e.what());
    }
}

void MainWindow::ConsumePendingLaunch() {
    std::string path;
    {
        std::lock_guard<std::mutex> lock(g_pendingLaunchMutex);
        path.swap(g_pendingLaunchPath);
    }
    if (path.empty()) return;
    // Launch exactly the chosen file. Rescanning here would replace the library
    // with that single executable and lose every other discovered title.
    LaunchGame(path);
}

void MainWindow::ConsumePendingFolder() {
    std::string path;
    {
        std::lock_guard<std::mutex> lock(g_pendingFolderMutex);
        path.swap(g_pendingFolderPath);
    }
    if (path.empty()) return;
    ScanForGames(path);
}

bool MainWindow::RequestApplicationClose() {
    if (closeRequested_) return false;
    closeRequested_ = true;
    closeDeadline_ = std::chrono::steady_clock::now() + std::chrono::seconds(6);
    if (executionTask_ && !executionTask_->IsFinished()) {
        shutdownBlocked_ = true;
        executionTask_->RequestStop();
        LOG_WARNING("GUI", "Application close requested; waiting for cooperative guest shutdown.");
        return false;
    }
    isRunning_ = false;
    return true;
}

float MainWindow::UiScale() const {
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    if (display.x < 1.0f || display.y < 1.0f) return 1.0f;
    return std::clamp((std::min)(display.x / 1280.0f, display.y / 720.0f), 0.55f, 3.0f);
}

int MainWindow::CarouselItemCount() const {
    return static_cast<int>(games_.size()) + 1;
}

const GameEntry* MainWindow::FocusedGame() const {
    if (focusedItem_ < 0 || focusedItem_ >= static_cast<int>(games_.size())) return nullptr;
    return &games_[static_cast<size_t>(focusedItem_)];
}

const GameEntry* MainWindow::GameByPath(const std::string& path) const {
    for (const GameEntry& game : games_) {
        if (game.ebootPath == path) return &game;
    }
    std::error_code ec;
    const std::string canonical = std::filesystem::weakly_canonical(path, ec).string();
    if (!ec) {
        for (const GameEntry& game : games_) {
            if (game.ebootPath == canonical) return &game;
        }
    }
    return nullptr;
}

bool MainWindow::IsRuntimeActive() const {
    return executionTask_ && !executionTask_->IsFinished();
}

ImTextureID MainWindow::TextureId(SDL_Texture* texture) {
    return static_cast<ImTextureID>(reinterpret_cast<intptr_t>(texture));
}

SDL_Texture* MainWindow::ArtTextureFor(const std::string& path) {
    if (path.empty() || !renderer_) return nullptr;
    const auto cached = artTextures_.find(path);
    if (cached != artTextures_.end()) return cached->second;

    DecodedImage image;
    std::string error;
    if (!LoadImageFile(path, image, error)) {
        LOG_WARNING("GUI", "Could not decode cover art '" + path + "': " + error);
        artTextures_.emplace(path, nullptr);
        return nullptr;
    }

    SDL_Texture* texture = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_RGBA32,
        SDL_TEXTUREACCESS_STATIC, image.width, image.height);
    if (!texture) {
        LOG_WARNING("GUI", "Could not create cover texture for '" + path + "': " +
            SDL_GetError());
        artTextures_.emplace(path, nullptr);
        return nullptr;
    }
    if (!SDL_UpdateTexture(texture, nullptr, image.rgba.data(), image.width * 4)) {
        LOG_WARNING("GUI", "Could not upload cover art '" + path + "': " + SDL_GetError());
        SDL_DestroyTexture(texture);
        artTextures_.emplace(path, nullptr);
        return nullptr;
    }
    SDL_SetTextureScaleMode(texture, SDL_SCALEMODE_LINEAR);
    SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
    LOG_INFO("GUI", "Loaded cover art " + std::to_string(image.width) + "x" +
        std::to_string(image.height) + " from " + path);
    artTextures_.emplace(path, texture);
    return texture;
}

void MainWindow::ClearArtTextures() {
    for (const auto& [path, texture] : artTextures_) {
        (void)path;
        if (texture) SDL_DestroyTexture(texture);
    }
    artTextures_.clear();
}

std::string MainWindow::ProfileStatePath() const {
    const char* basePath = SDL_GetBasePath(); // SDL-owned; do not free.
    if (basePath && *basePath) {
        return (std::filesystem::path(basePath) / "layra_profile.ini").string();
    }
    std::error_code ec;
    const auto current = std::filesystem::current_path(ec);
    const auto root = ec ? std::filesystem::path(".") : current;
    return (root / "layra_profile.ini").string();
}

void MainWindow::LoadProfileState() {
    activeProfile_ = 0;
    welcomeProfile_ = 0;
    scanPath_[0] = '\0';
    bool hasWelcome = false;

    std::ifstream file(ProfileStatePath());
    if (!file) return;
    std::string line;
    while (std::getline(file, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto equals = line.find('=');
        if (equals == std::string::npos) continue;
        const std::string key = line.substr(0, equals);
        const std::string value = line.substr(equals + 1);
        if (key == "folder") {
            std::snprintf(scanPath_.data(), scanPath_.size(), "%s", value.c_str());
            continue;
        }
        try {
            if (key == "active") activeProfile_ = std::stoi(value);
            else if (key == "welcome") { welcomeProfile_ = std::stoi(value); hasWelcome = true; }
        } catch (...) {
            // A hand-edited or truncated value falls back to the default profile.
        }
    }
    const int last = static_cast<int>(profiles_.size()) - 1;
    activeProfile_ = std::clamp(activeProfile_, 0, last);
    welcomeProfile_ = hasWelcome ? std::clamp(welcomeProfile_, 0, last) : activeProfile_;
}

void MainWindow::SaveProfileState() const {
    static bool warned = false;
    std::ofstream file(ProfileStatePath(), std::ios::trunc);
    if (!file) {
        if (!warned) {
            warned = true;
            LOG_WARNING("GUI", "Could not save profile selection to " + ProfileStatePath());
        }
        return;
    }
    file << "active=" << activeProfile_ << '\n';
    file << "welcome=" << welcomeProfile_ << '\n';
    file << "folder=" << scanPath_.data() << '\n';
}

void MainWindow::SelectProfile(int delta) {
    const int count = static_cast<int>(profiles_.size());
    if (count <= 0) return;
    welcomeProfile_ = ((welcomeProfile_ + delta) % count + count) % count;
    SaveProfileState();
    LOG_INFO("GUI", "Profile selection: " +
        profiles_[static_cast<size_t>(welcomeProfile_)].name);
}

void MainWindow::ScanForGames(const std::string& directory) {
    namespace fs = std::filesystem;
    std::string requested = directory;
    requested.erase(requested.begin(), std::find_if(requested.begin(), requested.end(),
        [](unsigned char c) { return !std::isspace(c); }));
    requested.erase(std::find_if(requested.rbegin(), requested.rend(),
        [](unsigned char c) { return !std::isspace(c); }).base(), requested.end());
    if (requested.size() >= 2 && requested.front() == '"' && requested.back() == '"') {
        requested = requested.substr(1, requested.size() - 2);
    }
    if (requested.empty()) {
        LOG_ERROR("GUI", "Game scan folder is empty.");
        return;
    }
    std::error_code ec;
    fs::path requestedPath = fs::weakly_canonical(fs::path(requested), ec);
    if (ec || (!fs::is_directory(requestedPath, ec) && !fs::is_regular_file(requestedPath, ec))) {
        LOG_ERROR("GUI", "Game scan path is not a directory or executable: " + requested);
        return;
    }
    const bool requestedFile = fs::is_regular_file(requestedPath, ec);
    fs::path root = requestedFile ? requestedPath.parent_path() : requestedPath;
    const std::string rootString = root.string();
    std::snprintf(scanPath_.data(), scanPath_.size(), "%s", rootString.c_str());
    SaveProfileState();
    LOG_INFO("GUI", "Scanning for PS5 executables under " + rootString);

    games_.clear();
    ClearArtTextures();
    libraryVisible_.clear();
    try {
        const auto scan = Core::Library::GameLibraryScanner::Scan(root);
        for (const auto& warning : scan.warnings) {
            LOG_WARNING("GUI", warning);
        }
        for (const auto& discovered : scan.games) {
            GameEntry entry;
            entry.title = discovered.title;
            entry.titleId = discovered.titleId;
            entry.version = discovered.version;
            entry.ebootPath = discovered.executablePath.string();
            entry.status = discovered.status;
            entry.complete = discovered.complete;
            entry.supported = discovered.supported;
            if (entry.title.empty()) entry.title = discovered.installRoot.filename().string();

            const fs::path sceSys = discovered.installRoot / "sce_sys";
            auto findAsset = [&](const char* name) -> std::string {
                std::error_code assetError;
                const fs::path candidate = sceSys / name;
                if (!fs::is_regular_file(candidate, assetError)) return {};
                const fs::path canonicalAsset = fs::weakly_canonical(candidate, assetError);
                return assetError ? std::string() : canonicalAsset.string();
            };
            entry.coverPath = findAsset("icon0.png");
            entry.heroPath = findAsset("pic0.png");
            if (entry.heroPath.empty()) entry.heroPath = findAsset("pic1.png");
            games_.push_back(std::move(entry));
        }
        for (const auto& content : scan.dlc) {
            LOG_INFO("GUI", "Classified DLC content " + content.title + " (" +
                content.titleId + "): " + content.executablePath.string());
        }
        LOG_INFO("GUI", "Game scan classified " + std::to_string(scan.games.size()) +
            " game(s), " + std::to_string(scan.dlc.size()) + " DLC content root(s).");
    } catch (const std::exception& e) {
        LOG_WARNING("GUI", std::string("Game scan warning: ") + e.what());
    }
    std::sort(games_.begin(), games_.end(),
        [](const auto& a, const auto& b) { return a.title < b.title; });
    lastScanRoot_ = root.string();
    if (focusedItem_ >= CarouselItemCount()) {
        focusedItem_ = (std::max)(0, CarouselItemCount() - 1);
    }
    libraryFocus_ = 0;
    libraryScroll_ = 0.0f;
    libraryFocusMoved_ = false;
    LOG_INFO("GUI", "Game scan complete: " + std::to_string(games_.size()) +
        " executable(s) found under " + root.string());
    if (uiTime_ > 1.0f) {
        Toast("Library updated  •  " + TitleCount(games_.size()));
    }
}

void MainWindow::OnOpenFileSelected(void* userdata, const char* const* filelist, int filter) {
    (void)userdata;
    (void)filter;
    if (!filelist) {
        LOG_ERROR("GUI", std::string("File dialog failed: ") + SDL_GetError());
        return;
    }
    if (!filelist[0]) return; // Cancelled.
    std::lock_guard<std::mutex> lock(g_pendingLaunchMutex);
    g_pendingLaunchPath = filelist[0];
}

void MainWindow::OnFolderSelected(void* userdata, const char* const* filelist, int filter) {
    (void)userdata;
    (void)filter;
    if (!filelist) {
        LOG_ERROR("GUI", std::string("Folder dialog failed: ") + SDL_GetError());
        return;
    }
    if (!filelist[0]) return; // Cancelled.
    std::lock_guard<std::mutex> lock(g_pendingFolderMutex);
    g_pendingFolderPath = filelist[0];
}

} // namespace Layra::GUI
