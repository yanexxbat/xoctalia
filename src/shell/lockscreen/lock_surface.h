#pragma once

#include "capture/screencopy_capture.h"
#include "config/config_service.h"
#include "core/timer_manager.h"
#include "render/animation/animation_manager.h"
#include "render/core/color.h"
#include "render/core/shared_texture_cache.h"
#include "render/core/texture_manager.h"
#include "render/scene/input_dispatcher.h"
#include "render/scene/node.h"
#include "shell/lockscreen/lockscreen_login_box.h"
#include "shell/render/blur_cache.h"
#include "shell/render/lockscreen_transition_types.h"
#include "ui/palette.h"
#include "wayland/surface.h"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

struct ext_session_lock_surface_v1;
struct ext_session_lock_v1;
struct wl_output;

class Button;
class Box;
class Flex;
class Glyph;
class HttpClient;
class Image;
class Input;
class Label;
class LockscreenTransitionCover;
class MprisService;
class Renderer;
class SessionActionRunner;
class WallpaperNode;
class WeatherService;
struct KeyboardEvent;
struct PointerEvent;
struct SessionPanelActionConfig;

class LockscreenWidgetsHost;
class ForeignSessionLock;
class ShellLayerSurface;

class LockSurface : public Surface {
public:
  explicit LockSurface(WaylandConnection& connection, ConfigService* config = nullptr);
  ~LockSurface() override;

  using Surface::initialize;
  bool initialize() override { return false; }
  bool initialize(ext_session_lock_v1* lock, wl_output* output, std::int32_t scale);
  // A lock surface from a foreign display backend (X11): drawn through a ShellLayerSurface the lock creates.
  bool initializeForeign(ForeignSessionLock& lock, wl_output* output);

  // The Surface frame API, shadowed so that a foreign lock surface draws through its ShellLayerSurface. Callers hold
  // LockSurface, never Surface, so these are the versions they reach; on Wayland they forward to Surface.
  void requestUpdate();
  void requestUpdateOnly();
  void requestLayout();
  void requestRedraw();
  void requestFrameTick();
  void renderNow();
  void discardPendingFrameCallback();
  void setFrameTickCallback(FrameTickCallback callback);
  [[nodiscard]] RenderTarget& renderTarget() noexcept;
  [[nodiscard]] std::uint32_t width() const noexcept;
  [[nodiscard]] std::uint32_t height() const noexcept;
  [[nodiscard]] wl_surface* wlSurface() const noexcept;
  void setLockedState(bool locked);
  void setPromptState(std::string user, std::string password, std::string status, bool error, bool authenticating);
  void setKeyboardIndicators(bool capsLock, bool hasMultipleLayouts, bool layoutSwitchable, std::string layoutLabel);
  void setTextureCache(SharedTextureCache* cache) noexcept { m_textureCache = cache; }
  void setWallpaperPath(std::string wallpaperPath);
  void setWallpaperFillMode(WallpaperFillMode fillMode);
  void setWallpaperCoverage(TextureCoverage coverage);
  void setWallpaperFillColor(Color fillColor);
  void setDesktopCapture(std::optional<ScreencopyImage> capture, bool useAsBackground);
  void configureTransition(
      std::optional<LockscreenTransitionKind> transition, const LockscreenTransitionParams& params, float durationMs
  );
  void startEnterTransition();
  void suppressEntryTransition();
  void startExitTransition();
  bool transitionInputReady() const noexcept;
  bool exitTransitionComplete() const noexcept;
  void setTransitionCallback(std::function<void()> callback) { m_transitionCallback = std::move(callback); }
  void setBackgroundStyle(float blurIntensity, float tintIntensity, const ColorSpec& tintColor);
  void setBlackout(bool blackout);
  bool isBlackout() const noexcept { return m_blackout; }
  void setOnLogin(std::function<void()> onLogin);
  void setOnCycleLayout(std::function<void()> onCycleLayout);
  void setOnPasswordChanged(std::function<void(const std::string&)> onPasswordChanged);
  void setLoginBoxServices(
      SessionActionRunner* sessionActions, MprisService* mpris, const WeatherService* weather, HttpClient* httpClient
  );
  void onThemeChanged();
  void onGpuResourcesInvalidated();
  void prepareForGraphicsReset() noexcept;
  void forceRepaintAfterResume();
  void onPointerEvent(const PointerEvent& event);
  void onKeyboardEvent(const KeyboardEvent& event);
  wl_output* output() const noexcept { return m_output; }
  void syncOutputScale(std::int32_t bufferScale, std::uint32_t configuredScaleNumerator);
  bool usesDesktopCaptureBackground() const noexcept;
  Node* widgetLayer() noexcept { return m_widgetLayer; }
  void setOutputKey(std::string outputKey) { m_outputKey = std::move(outputKey); }
  void setWidgetsHost(LockscreenWidgetsHost* host) noexcept { m_widgetsHost = host; }

  bool readyForSleep() const noexcept { return m_sleepFrameReady; }
  void setSleepReadyCallback(std::function<void()> callback) { m_sleepReadyCallback = std::move(callback); }

  static void handleConfigure(
      void* data, ext_session_lock_surface_v1* lockSurface, std::uint32_t serial, std::uint32_t width,
      std::uint32_t height
  );

protected:
  void render() override;
  void onFrameCallbackDone() override;

private:
  struct ForecastColumn {
    Flex* column = nullptr;
    Label* day = nullptr;
    Glyph* glyph = nullptr;
    Label* temps = nullptr;
  };

  enum class TransitionPhase : std::uint8_t {
    Disabled,
    Cover,
    FinalPrime,
    Ready,
    Entering,
    EnterEndpoint,
    Stable,
    Exiting,
    ExitEndpoint,
    ExitComplete,
  };

  void prepareFrame(bool needsUpdate, bool needsLayout);
  [[nodiscard]] bool ensureTransitionCaptureTexture();
  void layoutCoverOnly(std::uint32_t width, std::uint32_t height);
  void layoutTransitionCover();
  void syncTransitionCover();
  void cancelTransitionAnimation();
  void beginEnterAnimation();
  void notifyTransitionStateChanged();
  void invalidateSleepFrame();
  static void handleSleepFrameDone(void* data, wl_callback* callback, std::uint32_t callbackData);
  void applyWallpaperTexture();
  void applyBlurredDesktopTexture();
  void releaseCaptureTextures();
  void layoutScene(std::uint32_t width, std::uint32_t height);
  // Classic layout: centered avatar/name/password, round session buttons at the bottom, clock top-right.
  void layoutClassic(Renderer& renderer, float sw, float sh, const lockscreen_login_box::LoginBoxStyle& style);
  void setClassicVisible(bool visible);
  void rebuildClassicSessionButtons();
  void updateClassicClock();
  void scheduleClassicClockTick();
  void updateCopy();
  void syncRegularExtras(Renderer& renderer);
  void rebuildSessionButtons();
  void ensureLayoutChipInPasswordRow();
  std::vector<SessionPanelActionConfig> resolveSessionActions() const;
  lockscreen_login_box::LoginBoxStyle resolveLoginStyle() const;
  bool isLoginBoxEnabled() const;
  std::string resolveStatusText(const lockscreen_login_box::LoginBoxStyle& style, bool& isError) const;
  bool passwordFieldContainsPoint(float sceneX, float sceneY) const;
  void focusPasswordField();

  void onForeignFrameDone();
  void markSleepFrameShown();

  std::unique_ptr<ShellLayerSurface> m_foreign;
  FrameTickCallback m_frameTickCallback;
  ext_session_lock_surface_v1* m_lockSurface = nullptr;
  wl_output* m_output = nullptr;
  bool m_receivedConfigure = false;
  ConfigService* m_config = nullptr;
  // Declared before m_root so it outlives the scene: ~Node cancels its animations through this manager.
  AnimationManager m_animations;
  Node m_root;
  Node* m_backgroundLayer = nullptr;
  Node* m_widgetLayer = nullptr;
  LockscreenTransitionCover* m_transitionCover = nullptr;
  WallpaperNode* m_wallpaper = nullptr;
  Box* m_tintOverlay = nullptr;
  Box* m_backdrop = nullptr;
  Flex* m_loginPanel = nullptr;
  Flex* m_infoRow = nullptr;
  Flex* m_mediaBlock = nullptr;
  Image* m_mediaArt = nullptr;
  Glyph* m_mediaFallbackGlyph = nullptr;
  Flex* m_mediaTextColumn = nullptr;
  Label* m_mediaTitle = nullptr;
  Label* m_mediaArtist = nullptr;
  Flex* m_mediaControls = nullptr;
  Button* m_mediaPrevButton = nullptr;
  Button* m_mediaPlayPauseButton = nullptr;
  Button* m_mediaNextButton = nullptr;
  Flex* m_weatherBlock = nullptr;
  Flex* m_weatherCurrent = nullptr;
  Glyph* m_weatherGlyph = nullptr;
  Flex* m_weatherTextColumn = nullptr;
  Label* m_weatherTemp = nullptr;
  Label* m_weatherMeta = nullptr;
  Flex* m_forecastRow = nullptr;
  std::array<ForecastColumn, 5> m_forecastColumns{};
  Flex* m_authPanel = nullptr;
  Label* m_authLabel = nullptr;
  Flex* m_loginContentRow = nullptr;
  Input* m_passwordField = nullptr;
  Button* m_passwordRevealButton = nullptr;
  Button* m_loginButton = nullptr;
  Button* m_layoutChip = nullptr;
  Flex* m_sessionRow = nullptr;
  std::vector<Button*> m_sessionButtons;
  // Classic layout nodes.
  Flex* m_classicHeader = nullptr;
  Image* m_classicAvatar = nullptr;
  Glyph* m_classicAvatarFallback = nullptr;
  Label* m_classicName = nullptr;
  Flex* m_classicClockRow = nullptr;
  Label* m_classicDate = nullptr;
  Label* m_classicHours = nullptr;
  Label* m_classicColon = nullptr;
  Label* m_classicMinutes = nullptr;
  Flex* m_classicSessionRow = nullptr;
  std::vector<Button*> m_classicSessionButtons;
  std::vector<std::string> m_lastClassicSessionKeys;
  std::string m_classicAvatarPath;
  bool m_classicActive = false;
  Timer m_classicClockTimer;
  SharedTextureCache* m_textureCache = nullptr;
  SharedTextureCache::Lease m_wallpaperLease;
  SharedTextureCache::Lease m_pendingWallpaperLease;
  TextureHandle m_blurredWallpaperTexture{};
  TextureHandle m_blurredDesktopTexture{};
  TextureHandle m_transitionCaptureTexture{};
  BlurCache m_blurCache;
  BlurCache m_wallpaperBlurCache;
  std::optional<ScreencopyImage> m_desktopCapture;
  LockscreenTransitionKind m_transition = LockscreenTransitionKind::Fade;
  LockscreenTransitionParams m_transitionParams;
  TransitionPhase m_transitionPhase = TransitionPhase::Disabled;
  AnimationManager::Id m_transitionAnimation = 0;
  float m_transitionProgress = 1.0F;
  float m_transitionDurationMs = 1500.0F;
  float m_blurIntensity = 0.5F;
  float m_tintIntensity = 0.3F;
  ColorSpec m_tintColor = colorSpecFromRole(ColorRole::Surface);
  float m_regularContentScale = 1.0F;
  bool m_blackout = false;
  bool m_useDesktopCaptureBackground = false;
  bool m_enterTransitionRequested = false;
  bool m_captureDirty = true;
  std::string m_wallpaperPath;
  std::string m_shownWallpaperPath;
  std::string m_pendingWallpaperPath;
  WallpaperFillMode m_wallpaperFillMode = WallpaperFillMode::Crop;
  TextureCoverage m_wallpaperCoverage;
  Color m_wallpaperFillColor = rgba(0.0F, 0.0F, 0.0F, 0.0F);
  bool m_wallpaperDirty = false;
  InputDispatcher m_inputDispatcher;
  std::function<void()> m_onLogin;
  std::function<void()> m_onCycleLayout;
  std::function<void(const std::string&)> m_onPasswordChanged;
  bool m_locked = false;
  std::string m_user;
  std::string m_password;
  std::string m_status;
  bool m_error = false;
  bool m_authenticating = false;
  bool m_capsLock = false;
  bool m_hasMultipleLayouts = false;
  bool m_layoutSwitchable = false;
  std::string m_layoutLabel;
  std::string m_outputKey;
  LockscreenWidgetsHost* m_widgetsHost = nullptr;
  wl_callback* m_sleepFrameCallback = nullptr;
  bool m_sleepFrameReady = false;
  std::function<void()> m_sleepReadyCallback;
  std::function<void()> m_transitionCallback;

  SessionActionRunner* m_sessionActions = nullptr;
  MprisService* m_mpris = nullptr;
  const WeatherService* m_weather = nullptr;
  HttpClient* m_httpClient = nullptr;
  std::unordered_set<std::string> m_pendingArtDownloads;
  std::shared_ptr<void> m_aliveGuard = std::make_shared<int>(0);
  std::string m_lastArtUrl;
  std::string m_lastMediaTitle;
  std::string m_lastMediaArtist;
  std::string m_lastWeatherFingerprint;
  std::vector<std::string> m_lastSessionActionKeys;
};
