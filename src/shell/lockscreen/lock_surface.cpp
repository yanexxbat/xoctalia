#include "shell/lockscreen/lock_surface.h"

#include "shell/lockscreen/foreign_session_lock.h"
#include "shell/surface/shell_layer_surface.h"

#include "capture/screencopy_capture.h"
#include "core/log.h"
#include "core/ui_phase.h"
#include "dbus/mpris/mpris_art.h"
#include "dbus/mpris/mpris_service.h"
#include "ext-session-lock-v1-client-protocol.h"
#include "i18n/i18n.h"
#include "render/core/render_styles.h"
#include "render/core/shared_texture_cache.h"
#include "render/render_context.h"
#include "shell/lockscreen/lockscreen_login_box.h"
#include "shell/lockscreen/lockscreen_session_actions.h"
#include "shell/lockscreen/lockscreen_transition_cover.h"
#include "shell/lockscreen/lockscreen_widgets_host.h"
#include "shell/render/blur_cache.h"
#include "shell/render/wallpaper_node.h"
#include "shell/session/session_action_meta.h"
#include "shell/session/session_action_runner.h"
#include "system/weather_service.h"
#include "time/time_format.h"
#include "ui/builders.h"
#include "ui/controls/button.h"
#include "ui/controls/image.h"
#include "ui/controls/label.h"
#include "ui/palette.h"
#include "ui/style.h"
#include "util/clamp.h"
#include "wayland/wayland_connection.h"
#include "wayland/wayland_seat.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <pwd.h>
#include <unistd.h>
#include <vector>
#include <chrono>
#include <cmath>
#include <ctime>
#include <format>
#include <memory>
#include <string_view>
#include <tuple>
#include <utility>
#include <wayland-client-core.h>
#include <xkbcommon/xkbcommon-keysyms.h>

namespace {

  constexpr Logger kLog("lockscreen");

  const ext_session_lock_surface_v1_listener kLockSurfaceListener = {
      .configure = &LockSurface::handleConfigure,
  };

  constexpr float kMediaArtSize = lockscreen_login_box::kRegularMediaArtSize;
  constexpr float kClassicAvatarSize = 112.0F;
  constexpr float kClassicNameSize = 21.0F;
  constexpr float kClassicFieldWidth = 280.0F;
  constexpr float kClassicFieldHeight = 40.0F;
  constexpr float kClassicClockSize = 18.0F;
  constexpr float kClassicSessionCircle = 48.0F;
  constexpr float kClassicSessionGlyph = 24.0F;
  constexpr float kClassicSessionLabelSize = 16.0F;
  constexpr float kClassicSessionGap = 56.0F;
  constexpr float kWeatherGlyphSize = 28.0F;
  constexpr float kForecastGlyphSize = lockscreen_login_box::kRegularForecastGlyphSize;
  constexpr float kLayoutChipMaxWidth = 96.0F;
  constexpr int kForecastDayCountPaired = 3;
  constexpr int kForecastDayCountAlone = 5;
  constexpr float kWeatherCurrentMinText = 56.0F;

  int fitForecastDays(
      Renderer& renderer, float weatherBudget, float weatherGlyphSize, float forecastGlyphSize, float captionSize,
      int maxDays
  ) {
    if (maxDays <= 0 || weatherBudget <= 0.0F) {
      return 0;
    }
    // Vertical forecast column width is dominated by the hi/lo caption.
    const float tempsW = renderer.measureText("99°/99°", captionSize).width;
    const float dayW = renderer.measureText("Wed", captionSize).width;
    const float colW = std::max({tempsW, dayW, forecastGlyphSize}) + Style::spaceXs;
    const float currentMin = weatherGlyphSize + Style::spaceSm + kWeatherCurrentMinText;
    float remaining = weatherBudget - currentMin - Style::spaceMd;
    if (remaining < colW) {
      return 0;
    }
    const int fit = 1 + static_cast<int>((remaining - colW) / (colW + Style::spaceSm));
    return std::clamp(fit, 0, maxDays);
  }

  float forecastBlockWidth(Renderer& renderer, int dayCount, float forecastGlyphSize, float captionSize) {
    if (dayCount <= 0) {
      return 0.0F;
    }
    const float tempsW = renderer.measureText("99°/99°", captionSize).width;
    const float dayW = renderer.measureText("Wed", captionSize).width;
    const float colW = std::max({tempsW, dayW, forecastGlyphSize}) + Style::spaceXs;
    return colW * static_cast<float>(dayCount) + Style::spaceSm * static_cast<float>(dayCount - 1);
  }

  bool parseColorWallpaperPath(std::string_view path, Color& out) {
    constexpr std::string_view kPrefix = "color:";
    if (!path.starts_with(kPrefix)) {
      return false;
    }
    return tryParseHexColor(path.substr(kPrefix.size()), out);
  }

  ButtonVariant buttonVariantFor(SessionActionButtonVariant variant) {
    switch (variant) {
    case SessionActionButtonVariant::Default:
      return ButtonVariant::Default;
    case SessionActionButtonVariant::Primary:
      return ButtonVariant::Primary;
    case SessionActionButtonVariant::Secondary:
      return ButtonVariant::Secondary;
    case SessionActionButtonVariant::Destructive:
      return ButtonVariant::Destructive;
    case SessionActionButtonVariant::Outline:
      return ButtonVariant::Outline;
    case SessionActionButtonVariant::Ghost:
      return ButtonVariant::Ghost;
    }
    return ButtonVariant::Default;
  }

  // Default/Ghost use SurfaceContainer or clear fills that disappear on the
  // SurfaceContainer login panel; Outline gives a readable Surface chip.
  ButtonVariant lockscreenSessionVariant(SessionActionButtonVariant variant) {
    switch (variant) {
    case SessionActionButtonVariant::Default:
    case SessionActionButtonVariant::Ghost:
      return ButtonVariant::Outline;
    case SessionActionButtonVariant::Primary:
    case SessionActionButtonVariant::Secondary:
    case SessionActionButtonVariant::Destructive:
    case SessionActionButtonVariant::Outline:
      return buttonVariantFor(variant);
    }
    return ButtonVariant::Outline;
  }

  std::string weekdayAbbrev(const std::string& isoDate) {
    if (isoDate.size() != 10) {
      return isoDate;
    }
    std::tm tm{};
    tm.tm_year = std::stoi(isoDate.substr(0, 4)) - 1900;
    tm.tm_mon = std::stoi(isoDate.substr(5, 2)) - 1;
    tm.tm_mday = std::stoi(isoDate.substr(8, 2));
    if (std::mktime(&tm) == -1) {
      return isoDate;
    }
    const std::string weekday = formatStrftime("%a", tm);
    return weekday.empty() ? isoDate : weekday;
  }

  std::string todayIso(std::int32_t utcOffsetSeconds) {
    const auto now = std::chrono::system_clock::now() + std::chrono::seconds{utcOffsetSeconds};
    const std::time_t time = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
    gmtime_r(&time, &tm);
    return formatStrftime("%Y-%m-%d", tm);
  }

  // Full name from the passwd GECOS field (up to the first comma), else the login name.
  std::string classicDisplayName(const std::string& user) {
    std::string login = user;
    std::vector<char> buffer(16384);
    passwd pwd{};
    passwd* result = nullptr;
    const int rc = login.empty() ? getpwuid_r(getuid(), &pwd, buffer.data(), buffer.size(), &result)
                                 : getpwnam_r(login.c_str(), &pwd, buffer.data(), buffer.size(), &result);
    if (rc == 0 && result != nullptr) {
      if (login.empty() && result->pw_name != nullptr) {
        login = result->pw_name;
      }
      if (result->pw_gecos != nullptr) {
        std::string gecos = result->pw_gecos;
        gecos = gecos.substr(0, gecos.find(','));
        if (!gecos.empty()) {
          return gecos;
        }
      }
    }
    return login;
  }

  // shell.avatar_path, else ~/.face or ~/.face.icon (AccountsService is not consulted on the lock screen).
  std::string classicAvatarPath(const ConfigService* config) {
    if (config != nullptr && !config->config().shell.avatarPath.empty()) {
      return config->config().shell.avatarPath;
    }
    const char* home = std::getenv("HOME");
    if (home == nullptr || *home == '\0') {
      return {};
    }
    for (const char* name : {"/.face", "/.face.icon"}) {
      std::error_code ec;
      const std::string candidate = std::string(home) + name;
      if (std::filesystem::is_regular_file(candidate, ec)) {
        return candidate;
      }
    }
    return {};
  }

  // A bare ring like a classic login window: no fill until hovered or pressed.
  Button::ButtonPalette classicRingPalette() {
    const auto state = [](float bgAlpha, float fgAlpha) {
      return Button::ButtonStateColors{
          .bg = colorSpecFromRole(ColorRole::OnSurface, bgAlpha),
          .border = colorSpecFromRole(ColorRole::OnSurface, fgAlpha),
          .label = colorSpecFromRole(ColorRole::OnSurface, fgAlpha),
      };
    };
    return Button::ButtonPalette{
        .borderWidth = 1.5F,
        .normal = state(0.0F, 0.95F),
        .hover = state(0.14F, 1.0F),
        .pressed = state(0.26F, 1.0F),
        .disabled = state(0.0F, 0.4F),
    };
  }

  bool isClassicSessionAction(std::string_view action) {
    return action == "suspend" || action == "lock_and_suspend" || action == "reboot" || action == "shutdown";
  }

} // namespace

LockSurface::LockSurface(WaylandConnection& connection, ConfigService* config) : Surface(connection), m_config(config) {
  {
    auto backgroundLayer = ui::node({});
    backgroundLayer->setZIndex(0);
    m_backgroundLayer = m_root.addChild(std::move(backgroundLayer));
  }

  auto wallpaper = std::make_unique<WallpaperNode>();
  m_wallpaper = static_cast<WallpaperNode*>(m_backgroundLayer->addChild(std::move(wallpaper)));
  m_wallpaper->setZIndex(0);

  m_backgroundLayer->addChild(
      ui::box({
          .out = &m_tintOverlay,
          .visible = false,
          .configure = [](Box& box) { box.setZIndex(1); },
      })
  );

  m_backgroundLayer->addChild(
      ui::box({
          .out = &m_backdrop,
          .configure = [](Box& box) { box.setZIndex(-1); },
      })
  );

  {
    auto widgetLayer = ui::node({});
    widgetLayer->setZIndex(2);
    m_widgetLayer = m_root.addChild(std::move(widgetLayer));
  }

  m_root.addChild(
      ui::flex(
          FlexDirection::Vertical,
          {
              .out = &m_loginPanel,
              .align = FlexAlign::Stretch,
              .justify = FlexJustify::Start,
              .gap = Style::spaceSm,
              .paddingV = Style::spaceLg,
              .paddingH = Style::spaceLg,
              .configure = [](Flex& flex) { flex.setZIndex(2); },
          }
      )
  );

  // Classic layout header (avatar + name), the first row of the login panel; hidden in the other layouts.
  m_loginPanel->addChild(
      ui::flex(
          FlexDirection::Vertical,
          {
              .out = &m_classicHeader,
              .align = FlexAlign::Center,
              .justify = FlexJustify::Start,
              .gap = Style::spaceMd,
              .widthPolicy = FlexSizePolicy::Fill,
              .heightPolicy = FlexSizePolicy::Content,
              .visible = false,
          }
      )
  );
  m_classicHeader->addChild(
      ui::image({
          .out = &m_classicAvatar,
          .fit = ImageFit::Cover,
          .radius = kClassicAvatarSize * 0.5F,
          .width = kClassicAvatarSize,
          .height = kClassicAvatarSize,
          .visible = false,
          .configure = [this](Image& image) { image.setAsyncReadyCallback([this] { requestUpdate(); }); },
      })
  );
  m_classicHeader->addChild(
      ui::glyph({
          .out = &m_classicAvatarFallback,
          .glyph = "user-circle",
          .glyphSize = kClassicAvatarSize,
          .color = colorSpecFromRole(ColorRole::OnSurface),
          .visible = false,
      })
  );
  m_classicHeader->addChild(
      ui::label({
          .out = &m_classicName,
          .fontSize = kClassicNameSize,
          .fontWeight = FontWeight::Bold,
          .color = colorSpecFromRole(ColorRole::OnSurface),
          .maxLines = 1,
          .textAlign = TextAlign::Center,
          .configure = [](Label& label) { label.setShadow(rgba(0.0F, 0.0F, 0.0F, 0.35F), 0.0F, 1.0F); },
      })
  );

  m_loginPanel->addChild(
      ui::flex(
          FlexDirection::Horizontal,
          {
              .out = &m_infoRow,
              .align = FlexAlign::Center,
              .justify = FlexJustify::Start,
              .gap = Style::spaceMd,
              .widthPolicy = FlexSizePolicy::Fill,
              .heightPolicy = FlexSizePolicy::Content,
              .visible = false,
          }
      )
  );

  m_infoRow->addChild(
      ui::flex(
          FlexDirection::Horizontal,
          {
              .out = &m_mediaBlock,
              .align = FlexAlign::Center,
              .justify = FlexJustify::Start,
              .gap = Style::spaceSm,
              .widthPolicy = FlexSizePolicy::Fill,
              .heightPolicy = FlexSizePolicy::Content,
              .clipChildren = true,
              .flexGrow = 1.0F,
              .visible = false,
          }
      )
  );
  m_mediaBlock->addChild(
      ui::image({
          .out = &m_mediaArt,
          .fit = ImageFit::Cover,
          .radius = kMediaArtSize * 0.5F,
          .width = kMediaArtSize,
          .height = kMediaArtSize,
          .visible = false,
          .configure = [this](Image& image) { image.setAsyncReadyCallback([this] { requestUpdate(); }); },
      })
  );
  m_mediaBlock->addChild(
      ui::glyph({
          .out = &m_mediaFallbackGlyph,
          .glyph = "disc",
          .glyphSize = 18.0F,
          .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
          .visible = false,
      })
  );
  m_mediaBlock->addChild(
      ui::flex(
          FlexDirection::Vertical,
          {
              .out = &m_mediaTextColumn,
              .align = FlexAlign::Stretch,
              .justify = FlexJustify::Center,
              .gap = 2.0F,
              .widthPolicy = FlexSizePolicy::Fill,
              .heightPolicy = FlexSizePolicy::Content,
              .clipChildren = true,
              .flexGrow = 1.0F,
          }
      )
  );
  m_mediaTextColumn->addChild(
      ui::label({
          .out = &m_mediaTitle,
          .fontSize = Style::fontSizeBody,
          .fontWeight = FontWeight::Bold,
          .color = colorSpecFromRole(ColorRole::OnSurface),
          .maxLines = 1,
          .textAlign = TextAlign::Start,
      })
  );
  m_mediaTextColumn->addChild(
      ui::label({
          .out = &m_mediaArtist,
          .fontSize = Style::fontSizeCaption,
          .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
          .maxLines = 1,
          .textAlign = TextAlign::Start,
      })
  );

  m_mediaBlock->addChild(
      ui::flex(
          FlexDirection::Horizontal,
          {
              .out = &m_mediaControls,
              .align = FlexAlign::Center,
              .justify = FlexJustify::Start,
              .gap = 2.0F,
              .widthPolicy = FlexSizePolicy::Content,
              .heightPolicy = FlexSizePolicy::Content,
              .clipChildren = true,
              .flexGrow = 0.0F,
              .visible = false,
              .configure = [](Flex& flex) { flex.setZIndex(2); },
          }
      )
  );
  m_mediaControls->addChild(
      ui::button({
          .out = &m_mediaPrevButton,
          .glyph = "media-prev",
          .glyphSize = 14.0F,
          .variant = ButtonVariant::Ghost,
          .minWidth = 24.0F,
          .minHeight = 24.0F,
          .padding = 4.0F,
          .styleRadius = Style::radiusSm,
          .styleRadiusScale = 1.0F,
          .onClick =
              [this] {
                if (m_mpris != nullptr) {
                  (void)m_mpris->previousActive();
                  requestUpdate();
                }
              },
          .configure = [](Button& button) { button.setZIndex(2); },
      })
  );
  m_mediaControls->addChild(
      ui::button({
          .out = &m_mediaPlayPauseButton,
          .glyph = "media-play",
          .glyphSize = 14.0F,
          .variant = ButtonVariant::Ghost,
          .minWidth = 24.0F,
          .minHeight = 24.0F,
          .padding = 4.0F,
          .styleRadius = Style::radiusSm,
          .styleRadiusScale = 1.0F,
          .onClick =
              [this] {
                if (m_mpris != nullptr) {
                  (void)m_mpris->playPauseActive();
                  requestUpdate();
                }
              },
          .configure = [](Button& button) { button.setZIndex(2); },
      })
  );
  m_mediaControls->addChild(
      ui::button({
          .out = &m_mediaNextButton,
          .glyph = "media-next",
          .glyphSize = 14.0F,
          .variant = ButtonVariant::Ghost,
          .minWidth = 24.0F,
          .minHeight = 24.0F,
          .padding = 4.0F,
          .styleRadius = Style::radiusSm,
          .styleRadiusScale = 1.0F,
          .onClick =
              [this] {
                if (m_mpris != nullptr) {
                  (void)m_mpris->nextActive();
                  requestUpdate();
                }
              },
          .configure = [](Button& button) { button.setZIndex(2); },
      })
  );

  m_infoRow->addChild(
      ui::flex(
          FlexDirection::Horizontal,
          {
              .out = &m_weatherBlock,
              .align = FlexAlign::Center,
              .justify = FlexJustify::End,
              .gap = Style::spaceMd,
              .widthPolicy = FlexSizePolicy::Fill,
              .heightPolicy = FlexSizePolicy::Content,
              .clipChildren = true,
              .flexGrow = 1.0F,
              .visible = false,
          }
      )
  );
  m_weatherBlock->addChild(
      ui::flex(
          FlexDirection::Horizontal,
          {
              .out = &m_weatherCurrent,
              .align = FlexAlign::Center,
              .justify = FlexJustify::Start,
              .gap = Style::spaceSm,
              .widthPolicy = FlexSizePolicy::Content,
              .heightPolicy = FlexSizePolicy::Content,
              .clipChildren = true,
          }
      )
  );
  m_weatherCurrent->addChild(
      ui::glyph({
          .out = &m_weatherGlyph,
          .glyph = "weather-cloud",
          .glyphSize = kWeatherGlyphSize,
          .color = colorSpecFromRole(ColorRole::Primary),
      })
  );
  m_weatherCurrent->addChild(
      ui::flex(
          FlexDirection::Vertical,
          {
              .out = &m_weatherTextColumn,
              .align = FlexAlign::Stretch,
              .justify = FlexJustify::Center,
              .gap = 2.0F,
              .widthPolicy = FlexSizePolicy::Content,
              .heightPolicy = FlexSizePolicy::Content,
              .clipChildren = true,
          }
      )
  );
  m_weatherTextColumn->addChild(
      ui::label({
          .out = &m_weatherTemp,
          .fontSize = Style::fontSizeBody,
          .fontWeight = FontWeight::Bold,
          .color = colorSpecFromRole(ColorRole::Primary),
          .maxLines = 1,
          .textAlign = TextAlign::Start,
      })
  );
  m_weatherTextColumn->addChild(
      ui::label({
          .out = &m_weatherMeta,
          .fontSize = Style::fontSizeCaption,
          .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
          .maxLines = 1,
          .textAlign = TextAlign::Start,
      })
  );
  m_weatherBlock->addChild(
      ui::flex(
          FlexDirection::Horizontal,
          {
              .out = &m_forecastRow,
              .align = FlexAlign::Center,
              .justify = FlexJustify::Start,
              .gap = Style::spaceSm,
              .widthPolicy = FlexSizePolicy::Content,
              .heightPolicy = FlexSizePolicy::Content,
              .clipChildren = true,
          }
      )
  );
  for (auto& column : m_forecastColumns) {
    m_forecastRow->addChild(
        ui::flex(
            FlexDirection::Vertical,
            {
                .out = &column.column,
                .align = FlexAlign::Center,
                .justify = FlexJustify::Center,
                .gap = 2.0F,
                .widthPolicy = FlexSizePolicy::Content,
                .heightPolicy = FlexSizePolicy::Content,
                .visible = false,
            }
        )
    );
    column.column->addChild(
        ui::label({
            .out = &column.day,
            .fontSize = Style::fontSizeCaption,
            .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
            .maxLines = 1,
            .textAlign = TextAlign::Center,
        })
    );
    column.column->addChild(
        ui::glyph({
            .out = &column.glyph,
            .glyph = "weather-cloud",
            .glyphSize = kForecastGlyphSize,
            .color = colorSpecFromRole(ColorRole::Primary),
        })
    );
    column.column->addChild(
        ui::label({
            .out = &column.temps,
            .fontSize = Style::fontSizeCaption,
            .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
            .maxLines = 1,
            .textAlign = TextAlign::Center,
        })
    );
  }

  // Auth panel is a sibling of the login panel (child of root), not a flex row inside it.
  // It floats above (or below) the login box without affecting panel dimensions.
  m_root.addChild(
      ui::flex(
          FlexDirection::Horizontal,
          {
              .out = &m_authPanel,
              .align = FlexAlign::Center,
              .justify = FlexJustify::Center,
              .gap = Style::spaceXs,
              .paddingV = Style::spaceMd,
              .paddingH = Style::spaceMd,
              .widthPolicy = FlexSizePolicy::Fill,
              .heightPolicy = FlexSizePolicy::Content,
              .visible = false,
              .participatesInLayout = false,
              .configure = [](Flex& flex) { flex.setZIndex(7); },
          }
      )
  );
  m_authPanel->addChild(
      ui::label({
          .out = &m_authLabel,
          .fontSize = Style::fontSizeCaption,
          .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
          .maxLines = 1,
          .textAlign = TextAlign::Center,
          .configure = [](Label& label) {
            label.setZIndex(2);
            label.setFlexGrow(1.0F);
          },
      })
  );

  m_loginPanel->addChild(
      ui::flex(
          FlexDirection::Horizontal,
          {
              .out = &m_loginContentRow,
              .align = FlexAlign::Center,
              .justify = FlexJustify::Start,
              .gap = Style::spaceSm,
              .widthPolicy = FlexSizePolicy::Fill,
              .heightPolicy = FlexSizePolicy::Content,
          }
      )
  );

  m_loginContentRow->addChild(
      ui::button({
          .out = &m_layoutChip,
          .text = "",
          .glyph = "keyboard",
          .fontSize = Style::fontSizeCaption,
          .variant = ButtonVariant::Secondary,
          .visible = false,
          .onClick =
              [this] {
                if (m_onCycleLayout) {
                  m_onCycleLayout();
                }
              },
          .configure = [](Button& button) { button.setZIndex(2); },
      })
  );

  m_loginContentRow->addChild(
      ui::input({
          .out = &m_passwordField,
          .placeholder = i18n::tr("lockscreen.password-placeholder"),
          .passwordMode = true,
          .onChange =
              [this](const std::string& value) {
                if (m_onPasswordChanged) {
                  m_onPasswordChanged(value);
                }
              },
          .onSubmit =
              [this](const std::string& /*value*/) {
                if (m_onLogin) {
                  m_onLogin();
                }
              },
          .configure =
              [](Input& input) {
                input.setZIndex(2);
                input.setFlexGrow(1.0F);
              },
      })
  );

  m_loginContentRow->addChild(
      ui::button({
          .out = &m_passwordRevealButton,
          .text = "",
          .glyph = "eye",
          .glyphSize = 16.0F,
          .variant = ButtonVariant::Ghost,
          .onClick =
              [this] {
                if (m_passwordField == nullptr) {
                  return;
                }
                const bool revealed = !m_passwordField->passwordRevealed();
                m_passwordField->setPasswordRevealed(revealed);
                if (m_passwordRevealButton != nullptr) {
                  m_passwordRevealButton->setGlyph(revealed ? "eye-off" : "eye");
                }
              },
          .configure = [](Button& button) { button.setZIndex(2); },
      })
  );

  m_loginContentRow->addChild(
      ui::button({
          .out = &m_loginButton,
          .text = "",
          .glyph = "check",
          .glyphSize = 16.0F,
          .variant = ButtonVariant::Primary,
          .onClick =
              [this] {
                if (m_onLogin) {
                  m_onLogin();
                }
              },
          .configure = [](Button& button) { button.setZIndex(2); },
      })
  );

  m_loginPanel->addChild(
      ui::flex(
          FlexDirection::Horizontal,
          {
              .out = &m_sessionRow,
              .align = FlexAlign::Stretch,
              .justify = FlexJustify::SpaceBetween,
              .gap = Style::spaceSm,
              .widthPolicy = FlexSizePolicy::Fill,
              .heightPolicy = FlexSizePolicy::Content,
              .visible = false,
          }
      )
  );

  // Classic layout: clock in the top-right corner (minutes in the theme colour) and labelled round session
  // buttons along the bottom edge. Both are positioned by layoutClassic().
  m_root.addChild(
      ui::flex(
          FlexDirection::Horizontal,
          {
              .out = &m_classicClockRow,
              .align = FlexAlign::Center,
              .justify = FlexJustify::End,
              .gap = Style::spaceMd,
              .widthPolicy = FlexSizePolicy::Content,
              .heightPolicy = FlexSizePolicy::Content,
              .visible = false,
              .participatesInLayout = false,
              .configure = [](Flex& flex) { flex.setZIndex(3); },
          }
      )
  );
  {
    const auto clockLabel = [](Label** out, ColorRole role, FontWeight weight) {
      return ui::label({
          .out = out,
          .fontSize = kClassicClockSize,
          .fontWeight = weight,
          .color = colorSpecFromRole(role),
          .maxLines = 1,
          .configure = [](Label& label) { label.setShadow(rgba(0.0F, 0.0F, 0.0F, 0.35F), 0.0F, 1.0F); },
      });
    };
    m_classicClockRow->addChild(clockLabel(&m_classicDate, ColorRole::OnSurface, FontWeight::Normal));
    Flex* time = nullptr;
    m_classicClockRow->addChild(ui::flex(
        FlexDirection::Horizontal,
        {
            .out = &time,
            .align = FlexAlign::Center,
            .gap = 0.0F,
            .widthPolicy = FlexSizePolicy::Content,
            .heightPolicy = FlexSizePolicy::Content,
        }
    ));
    time->addChild(clockLabel(&m_classicHours, ColorRole::OnSurface, FontWeight::Bold));
    time->addChild(clockLabel(&m_classicColon, ColorRole::OnSurface, FontWeight::Bold));
    time->addChild(clockLabel(&m_classicMinutes, ColorRole::Primary, FontWeight::Bold));
    m_classicColon->setText(":");
  }

  m_root.addChild(
      ui::flex(
          FlexDirection::Horizontal,
          {
              .out = &m_classicSessionRow,
              .align = FlexAlign::Start,
              .justify = FlexJustify::Center,
              .gap = kClassicSessionGap,
              .widthPolicy = FlexSizePolicy::Content,
              .heightPolicy = FlexSizePolicy::Content,
              .visible = false,
              .participatesInLayout = false,
              .configure = [](Flex& flex) { flex.setZIndex(3); },
          }
      )
  );

  {
    auto transitionCover = std::make_unique<LockscreenTransitionCover>();
    transitionCover->setVisible(false);
    transitionCover->setZIndex(1000);
    m_transitionCover = static_cast<LockscreenTransitionCover*>(m_root.addChild(std::move(transitionCover)));
  }

  m_inputDispatcher.setSceneRoot(&m_root);
  m_inputDispatcher.setCursorShapeCallback([this](std::uint32_t serial, std::uint32_t shape) {
    m_connection.setCursorShape(serial, shape);
  });

  setSceneRoot(&m_root);
  setAnimationManager(&m_animations);
  m_root.setAnimationManager(&m_animations);
  setConfigureCallback([this](std::uint32_t /*width*/, std::uint32_t /*height*/) { requestLayout(); });
  setPrepareFrameCallback([this](bool needsUpdate, bool needsLayout) { prepareFrame(needsUpdate, needsLayout); });
  requestUpdate();
}

LockSurface::~LockSurface() {
  if (m_widgetsHost != nullptr) {
    m_widgetsHost->detachSurface(*this);
  }
  invalidateSleepFrame();
  m_aliveGuard.reset();
  releaseCaptureTextures();
  m_connection.unregisterSurface(m_surface);
  if (m_lockSurface != nullptr) {
    // If get_lock_surface raced with the output disappearing server-side, some
    // compositors (e.g. Hyprland) silently drop the request without binding the
    // new object id. The compositor otherwise sends the first configure event
    // immediately, so "output gone and no configure ever received" identifies
    // such a zombie proxy: sending its destructor request would be answered
    // with a fatal invalid-object protocol error. Destroy it client-side only.
    const bool outputGone = m_connection.findOutputByWl(m_output) == nullptr;
    if (!m_receivedConfigure && outputGone) {
      wl_proxy_destroy(reinterpret_cast<wl_proxy*>(m_lockSurface));
    } else {
      ext_session_lock_surface_v1_destroy(m_lockSurface);
    }
    m_lockSurface = nullptr;
  }
}

void LockSurface::setLoginBoxServices(
    SessionActionRunner* sessionActions, MprisService* mpris, const WeatherService* weather, HttpClient* httpClient
) {
  m_sessionActions = sessionActions;
  m_mpris = mpris;
  m_weather = weather;
  m_httpClient = httpClient;
  rebuildSessionButtons();
  requestUpdate();
}

bool LockSurface::initialize(ext_session_lock_v1* lock, wl_output* output, std::int32_t scale) {
  if (lock == nullptr || output == nullptr || renderContext() == nullptr) {
    return false;
  }

  if (const auto* outputInfo = m_connection.findOutputByWl(output); outputInfo != nullptr) {
    setConfiguredScaleNumerator(
        outputInfo->configuredScaleNumerator > 0 ? static_cast<std::uint32_t>(outputInfo->configuredScaleNumerator) : 1U
    );
    setBufferScale(outputInfo->scale);
  } else {
    setBufferScale(scale);
  }

  // Upload the immutable cover before the lock request is flushed. The first
  // configured lock-surface frame can then be the captured desktop immediately.
  if (m_transitionPhase == TransitionPhase::Cover && !ensureTransitionCaptureTexture()) {
    m_transitionPhase = TransitionPhase::Disabled;
    m_transitionProgress = 1.0F;
    syncTransitionCover();
  }

  if (!createWlSurface()) {
    return false;
  }

  // Keep the lock surface out of text-input-v3; it can leave Chromium's fcitx
  // context inactive after unlock. Password input still uses wl_keyboard.

  m_output = output;
  m_connection.registerSurfaceOutput(m_surface, output);
  m_lockSurface = ext_session_lock_v1_get_lock_surface(lock, m_surface, output);
  if (m_lockSurface == nullptr) {
    destroySurface();
    return false;
  }

  if (ext_session_lock_surface_v1_add_listener(m_lockSurface, &kLockSurfaceListener, this) != 0) {
    ext_session_lock_surface_v1_destroy(m_lockSurface);
    m_lockSurface = nullptr;
    destroySurface();
    return false;
  }

  // The session must lock at once; images on the lock screen fill in as they decode.
  setHoldFirstFrameForPendingContent(false);
  setRunning(true);
  return true;
}

bool LockSurface::initializeForeign(ForeignSessionLock& lock, wl_output* output) {
  if (output == nullptr || renderContext() == nullptr) {
    return false;
  }
  if (m_transitionPhase == TransitionPhase::Cover && !ensureTransitionCaptureTexture()) {
    m_transitionPhase = TransitionPhase::Disabled;
    m_transitionProgress = 1.0F;
    syncTransitionCover();
  }

  std::unique_ptr<ShellLayerSurface> surface = lock.createSurface(output);
  if (surface == nullptr) {
    return false;
  }
  surface->setRenderContext(renderContext());
  surface->setAnimationManager(&m_animations);
  surface->setSceneRoot(&m_root);
  surface->setConfigureCallback([this](std::uint32_t /*width*/, std::uint32_t /*height*/) { requestLayout(); });
  surface->setPrepareFrameCallback([this](bool needsUpdate, bool needsLayout) {
    prepareFrame(needsUpdate, needsLayout);
  });
  if (m_frameTickCallback) {
    surface->setFrameTickCallback(m_frameTickCallback);
  }
  surface->setFrameDoneCallback([this] { onForeignFrameDone(); });
  if (!surface->initialize(output)) {
    return false;
  }
  m_foreign = std::move(surface);
  m_output = output;
  m_receivedConfigure = true;
  requestUpdate();
  requestRedraw();
  return true;
}

void LockSurface::requestUpdate() {
  if (m_foreign != nullptr) {
    m_foreign->requestUpdate();
  } else {
    Surface::requestUpdate();
  }
}

void LockSurface::requestUpdateOnly() {
  if (m_foreign != nullptr) {
    m_foreign->requestUpdateOnly();
  } else {
    Surface::requestUpdateOnly();
  }
}

void LockSurface::requestLayout() {
  if (m_foreign != nullptr) {
    m_foreign->requestLayout();
  } else {
    Surface::requestLayout();
  }
}

void LockSurface::requestRedraw() {
  if (m_foreign != nullptr) {
    m_foreign->requestRedraw();
  } else {
    Surface::requestRedraw();
  }
}

void LockSurface::requestFrameTick() {
  if (m_foreign != nullptr) {
    m_foreign->requestFrameTick();
  } else {
    Surface::requestFrameTick();
  }
}

void LockSurface::renderNow() {
  if (m_foreign != nullptr) {
    m_foreign->renderNow();
  } else {
    Surface::renderNow();
  }
}

void LockSurface::discardPendingFrameCallback() {
  if (m_foreign == nullptr) {
    Surface::discardPendingFrameCallback();
  }
}

void LockSurface::setFrameTickCallback(FrameTickCallback callback) {
  m_frameTickCallback = callback;
  if (m_foreign != nullptr) {
    m_foreign->setFrameTickCallback(std::move(callback));
  } else {
    Surface::setFrameTickCallback(std::move(callback));
  }
}

RenderTarget& LockSurface::renderTarget() noexcept {
  return m_foreign != nullptr ? m_foreign->renderTarget() : Surface::renderTarget();
}

std::uint32_t LockSurface::width() const noexcept { return m_foreign != nullptr ? m_foreign->width() : Surface::width(); }

std::uint32_t LockSurface::height() const noexcept {
  return m_foreign != nullptr ? m_foreign->height() : Surface::height();
}

wl_surface* LockSurface::wlSurface() const noexcept {
  return m_foreign != nullptr ? m_foreign->wlSurface() : Surface::wlSurface();
}

void LockSurface::onForeignFrameDone() {
  // A foreign backend reports each presented frame; treat it as the frame callback of that frame, including the
  // sleep-frame check the Wayland path arms in render().
  if (m_locked
      && !m_sleepFrameReady
      && (m_transitionPhase == TransitionPhase::Disabled
          || m_transitionPhase == TransitionPhase::EnterEndpoint
          || m_transitionPhase == TransitionPhase::Stable)) {
    markSleepFrameShown();
  }
  onFrameCallbackDone();
}

void LockSurface::syncOutputScale(std::int32_t bufferScale, std::uint32_t configuredScaleNumerator) {
  if (m_foreign != nullptr) {
    return; // X11 has a single UI scale; the foreign surface follows it
  }
  updateOutputScale(bufferScale, configuredScaleNumerator);
}

void LockSurface::setLockedState(bool locked) {
  if (m_locked == locked) {
    return;
  }
  m_locked = locked;
  if (m_locked) {
    // Never carry a revealed password across lock cycles.
    if (m_passwordField != nullptr) {
      m_passwordField->setPasswordRevealed(false);
    }
    if (m_passwordRevealButton != nullptr) {
      m_passwordRevealButton->setGlyph("eye");
    }
    focusPasswordField();
    scheduleClassicClockTick();
  } else {
    m_inputDispatcher.setFocus(nullptr);
    m_classicClockTimer.stop();
  }
  requestUpdate();
}

bool LockSurface::passwordFieldContainsPoint(float sceneX, float sceneY) const {
  return m_passwordField != nullptr && m_passwordField->containsScenePoint(sceneX, sceneY);
}

void LockSurface::focusPasswordField() {
  if (!m_locked || m_blackout || m_passwordField == nullptr) {
    return;
  }
  m_inputDispatcher.setFocus(m_passwordField->inputArea());
}

void LockSurface::setPromptState(
    std::string user, std::string password, std::string status, bool error, bool authenticating
) {
  if (m_user == user
      && m_password == password
      && m_status == status
      && m_error == error
      && m_authenticating == authenticating) {
    return;
  }
  m_user = std::move(user);
  m_password = std::move(password);
  m_status = std::move(status);
  m_error = error;
  m_authenticating = authenticating;
  requestUpdate();
}

void LockSurface::setKeyboardIndicators(
    bool capsLock, bool hasMultipleLayouts, bool layoutSwitchable, std::string layoutLabel
) {
  if (m_capsLock == capsLock
      && m_hasMultipleLayouts == hasMultipleLayouts
      && m_layoutSwitchable == layoutSwitchable
      && m_layoutLabel == layoutLabel) {
    return;
  }
  m_capsLock = capsLock;
  m_hasMultipleLayouts = hasMultipleLayouts;
  m_layoutSwitchable = layoutSwitchable;
  m_layoutLabel = std::move(layoutLabel);
  requestUpdate();
}

void LockSurface::setWallpaperPath(std::string wallpaperPath) {
  if (m_wallpaperPath == wallpaperPath) {
    return;
  }

  if (m_blurredWallpaperTexture.id != 0 && renderContext() != nullptr) {
    renderContext()->backend().makeCurrentNoSurface();
    renderContext()->textureManager().unload(m_blurredWallpaperTexture);
    m_blurredWallpaperTexture = {};
  }

  // Keep the current wallpaper visible until applyWallpaperTexture() loads the new path.
  m_wallpaperPath = std::move(wallpaperPath);
  m_wallpaperDirty = true;
  requestLayout();
}

void LockSurface::setWallpaperFillMode(WallpaperFillMode fillMode) {
  if (m_wallpaperFillMode == fillMode) {
    return;
  }
  m_wallpaperFillMode = fillMode;
  if (m_wallpaper != nullptr) {
    m_wallpaper->setFillMode(m_wallpaperFillMode);
  }
  requestRedraw();
}

void LockSurface::setWallpaperCoverage(TextureCoverage coverage) {
  if (m_wallpaperCoverage == coverage) {
    return;
  }
  m_wallpaperCoverage = coverage;
  m_wallpaperDirty = true;
  requestLayout();
}

void LockSurface::setWallpaperFillColor(Color fillColor) {
  if (m_wallpaperFillColor == fillColor) {
    return;
  }
  m_wallpaperFillColor = fillColor;
  if (m_wallpaper != nullptr) {
    m_wallpaper->setFillColor(m_wallpaperFillColor);
  }
  if (m_backdrop != nullptr) {
    m_backdrop->setVisible(m_wallpaperFillColor.a > 0.0F);
    m_backdrop->setStyle(
        RoundedRectStyle{
            .fill = m_wallpaperFillColor,
            .fillMode = FillMode::Solid,
        }
    );
  }
  requestRedraw();
}

void LockSurface::setDesktopCapture(std::optional<ScreencopyImage> capture, bool useAsBackground) {
  m_desktopCapture = std::move(capture);
  m_useDesktopCaptureBackground = useAsBackground && m_desktopCapture.has_value() && !m_desktopCapture->rgba.empty();
  m_captureDirty = true;
  releaseCaptureTextures();
  requestLayout();
}

bool LockSurface::usesDesktopCaptureBackground() const noexcept {
  return m_useDesktopCaptureBackground && m_desktopCapture.has_value() && !m_desktopCapture->rgba.empty();
}

void LockSurface::configureTransition(
    std::optional<LockscreenTransitionKind> transition, const LockscreenTransitionParams& params, float durationMs
) {
  invalidateSleepFrame();
  cancelTransitionAnimation();
  m_transitionParams = params;
  m_transitionDurationMs = std::max(0.0F, durationMs);
  m_transitionProgress = 1.0F;
  m_enterTransitionRequested = false;

  if (!transition.has_value() || m_blackout || !m_desktopCapture.has_value() || m_desktopCapture->rgba.empty()) {
    m_transitionPhase = TransitionPhase::Disabled;
    syncTransitionCover();
    return;
  }

  m_transition = *transition;
  m_transitionProgress = 0.0F;
  m_transitionPhase = TransitionPhase::Cover;
  syncTransitionCover();
  requestLayout();
}

void LockSurface::startEnterTransition() {
  m_enterTransitionRequested = true;
  if (m_transitionPhase == TransitionPhase::Ready) {
    beginEnterAnimation();
  }
}

void LockSurface::startExitTransition() {
  invalidateSleepFrame();
  m_enterTransitionRequested = false;
  if (m_transitionPhase == TransitionPhase::ExitComplete
      || m_transitionPhase == TransitionPhase::ExitEndpoint
      || m_transitionPhase == TransitionPhase::Exiting) {
    return;
  }

  if (m_transitionPhase != TransitionPhase::Disabled && m_transitionCaptureTexture.id == 0) {
    (void)ensureTransitionCaptureTexture();
  }
  if (m_transitionPhase == TransitionPhase::Disabled || m_transitionCaptureTexture.id == 0) {
    m_transitionPhase = TransitionPhase::ExitComplete;
    notifyTransitionStateChanged();
    return;
  }

  cancelTransitionAnimation();
  syncTransitionCover();
  if (m_transitionProgress <= 0.0F) {
    m_transitionProgress = 0.0F;
    m_transitionPhase = TransitionPhase::ExitEndpoint;
    syncTransitionCover();
    requestRedraw();
    return;
  }

  m_transitionPhase = TransitionPhase::Exiting;
  syncTransitionCover();
  const float durationMs = m_transitionDurationMs * m_transitionProgress;
  m_transitionAnimation = m_animations.animateTimer(
      m_transitionProgress, 0.0F, durationMs, Easing::EaseInOutCubic,
      [this](float progress) {
        m_transitionProgress = progress;
        syncTransitionCover();
      },
      [this] {
        m_transitionAnimation = 0;
        m_transitionProgress = 0.0F;
        m_transitionPhase = TransitionPhase::ExitEndpoint;
        syncTransitionCover();
        requestRedraw();
      },
      this
  );
  requestRedraw();
}

void LockSurface::suppressEntryTransition() {
  const bool entering = m_transitionPhase == TransitionPhase::Cover
      || m_transitionPhase == TransitionPhase::FinalPrime
      || m_transitionPhase == TransitionPhase::Ready
      || m_transitionPhase == TransitionPhase::Entering
      || m_transitionPhase == TransitionPhase::EnterEndpoint;
  if (entering) {
    invalidateSleepFrame();
    discardPendingFrameCallback();
  }
  cancelTransitionAnimation();
  m_enterTransitionRequested = false;
  m_transitionPhase = TransitionPhase::Disabled;
  m_transitionProgress = 1.0F;
  auto captureTexture = std::exchange(m_transitionCaptureTexture, {});
  syncTransitionCover();
  if (captureTexture.id != 0 && renderContext() != nullptr) {
    renderContext()->backend().makeCurrentNoSurface();
    renderContext()->textureManager().unload(captureTexture);
  }
  if (!m_useDesktopCaptureBackground) {
    m_desktopCapture.reset();
  }
  m_captureDirty = true;
  requestLayout();
  requestRedraw();
}

bool LockSurface::transitionInputReady() const noexcept {
  return m_transitionPhase == TransitionPhase::Disabled || m_transitionPhase == TransitionPhase::Stable;
}

bool LockSurface::exitTransitionComplete() const noexcept {
  return m_transitionPhase == TransitionPhase::Disabled || m_transitionPhase == TransitionPhase::ExitComplete;
}

void LockSurface::setBackgroundStyle(float blurIntensity, float tintIntensity, const ColorSpec& tintColor) {
  if (m_blurIntensity == blurIntensity && m_tintIntensity == tintIntensity && m_tintColor == tintColor) {
    return;
  }
  m_blurIntensity = blurIntensity;
  m_tintIntensity = tintIntensity;
  m_tintColor = tintColor;
  m_captureDirty = true;
  m_blurCache.invalidate();
  m_wallpaperDirty = true;
  m_wallpaperBlurCache.invalidate();
  requestLayout();
}

void LockSurface::setBlackout(bool blackout) {
  if (m_blackout == blackout) {
    return;
  }
  invalidateSleepFrame();
  m_blackout = blackout;
  if (m_blackout) {
    m_inputDispatcher.setFocus(nullptr);
    cancelTransitionAnimation();
    m_transitionPhase = TransitionPhase::Disabled;
    m_transitionProgress = 1.0F;
    syncTransitionCover();
    notifyTransitionStateChanged();
  }
  requestLayout();
}

void LockSurface::setOnLogin(std::function<void()> onLogin) { m_onLogin = std::move(onLogin); }

void LockSurface::setOnCycleLayout(std::function<void()> onCycleLayout) { m_onCycleLayout = std::move(onCycleLayout); }

void LockSurface::setOnPasswordChanged(std::function<void(const std::string&)> onPasswordChanged) {
  m_onPasswordChanged = std::move(onPasswordChanged);
}

void LockSurface::onPointerEvent(const PointerEvent& event) {
  if (m_blackout) {
    return;
  }

  switch (event.type) {
  case PointerEvent::Type::Enter:
    m_inputDispatcher.pointerEnter(static_cast<float>(event.sx), static_cast<float>(event.sy), event.serial);
    break;
  case PointerEvent::Type::Leave:
    m_inputDispatcher.pointerLeave();
    break;
  case PointerEvent::Type::Motion:
    m_inputDispatcher.pointerMotion(static_cast<float>(event.sx), static_cast<float>(event.sy), event.serial);
    break;
  case PointerEvent::Type::Button: {
    const bool pressed = event.pressed;
    const auto x = static_cast<float>(event.sx);
    const auto y = static_cast<float>(event.sy);
    if (m_locked && pressed && passwordFieldContainsPoint(x, y)) {
      focusPasswordField();
    }
    m_inputDispatcher.pointerButton(x, y, event.button, pressed, event.serial, event.time, event.touch);
    if (m_locked && pressed && passwordFieldContainsPoint(x, y)) {
      focusPasswordField();
      requestRedraw();
    }
    break;
  }
  case PointerEvent::Type::Axis:
    m_inputDispatcher.pointerAxis(
        static_cast<float>(event.sx), static_cast<float>(event.sy), event.axis, event.axisSource, event.axisValue,
        event.axisDiscrete, event.axisValue120, event.axisLines
    );
    break;
  }

  if (m_root.paintDirty() || m_root.layoutDirty()) {
    if (m_root.layoutDirty()) {
      requestLayout();
    } else {
      requestRedraw();
    }
  }
}

void LockSurface::onThemeChanged() {
  m_captureDirty = true;
  requestLayout();
}

void LockSurface::onKeyboardEvent(const KeyboardEvent& event) {
  if (m_blackout) {
    return;
  }

  if (m_locked && event.pressed) {
    if (event.sym == XKB_KEY_XF86AudioPlay) {
      m_connection.stopKeyRepeat();
      if (m_mpris != nullptr) {
        (void)m_mpris->playPauseActive();
        requestUpdate();
      }
      return;
    }
    if (event.sym == XKB_KEY_XF86AudioPause) {
      m_connection.stopKeyRepeat();
      if (m_mpris != nullptr) {
        (void)m_mpris->pauseActive();
        requestUpdate();
      }
      return;
    }
    if (event.sym == XKB_KEY_XF86AudioNext) {
      m_connection.stopKeyRepeat();
      if (m_mpris != nullptr) {
        (void)m_mpris->nextActive();
        requestUpdate();
      }
      return;
    }
    if (event.sym == XKB_KEY_XF86AudioPrev) {
      m_connection.stopKeyRepeat();
      if (m_mpris != nullptr) {
        (void)m_mpris->previousActive();
        requestUpdate();
      }
      return;
    }
  }

  if (m_locked
      && event.pressed
      && m_passwordField != nullptr
      && m_inputDispatcher.focusedArea() != m_passwordField->inputArea()) {
    focusPasswordField();
  }
  m_inputDispatcher.keyEvent(event.sym, event.utf32, event.modifiers, event.pressed, event.preedit);
  if (m_root.paintDirty() || m_root.layoutDirty()) {
    if (m_root.layoutDirty()) {
      requestLayout();
    } else {
      requestRedraw();
    }
  }
}

void LockSurface::handleConfigure(
    void* data, ext_session_lock_surface_v1* lockSurface, std::uint32_t serial, std::uint32_t width,
    std::uint32_t height
) {
  auto* self = static_cast<LockSurface*>(data);
  self->m_receivedConfigure = true;
  if (self->width() != width || self->height() != height) {
    self->invalidateSleepFrame();
  }
  ext_session_lock_surface_v1_ack_configure(lockSurface, serial);
  self->Surface::onConfigure(width, height);
}

bool LockSurface::ensureTransitionCaptureTexture() {
  if (m_transitionCaptureTexture.id != 0) {
    return true;
  }
  if (renderContext() == nullptr
      || !m_desktopCapture.has_value()
      || m_desktopCapture->rgba.empty()
      || m_desktopCapture->width <= 0
      || m_desktopCapture->height <= 0) {
    return false;
  }

  auto& backend = renderContext()->backend();
  if (!backend.makeCurrentNoSurface()) {
    return false;
  }
  const auto& capture = *m_desktopCapture;
  m_transitionCaptureTexture =
      renderContext()->textureManager().loadFromRgba(capture.rgba.data(), capture.width, capture.height, false);
  syncTransitionCover();
  return m_transitionCaptureTexture.id != 0;
}

void LockSurface::layoutCoverOnly(std::uint32_t width, std::uint32_t height) {
  const auto sw = static_cast<float>(width);
  const auto sh = static_cast<float>(height);
  m_root.setSize(sw, sh);
  m_backgroundLayer->setVisible(false);
  m_widgetLayer->setVisible(false);
  m_loginPanel->setVisible(false);
  m_authPanel->setVisible(false);
  layoutTransitionCover();
  syncTransitionCover();
}

void LockSurface::layoutTransitionCover() {
  if (m_transitionCover == nullptr) {
    return;
  }
  const auto sw = static_cast<float>(width());
  const auto sh = static_cast<float>(height());
  m_transitionCover->setPosition(0.0F, 0.0F);
  m_transitionCover->setSize(sw, sh);
  m_transitionParams.aspectRatio = sh > 0.0F ? sw / sh : 1.0F;
}

void LockSurface::syncTransitionCover() {
  if (m_transitionCover == nullptr) {
    return;
  }

  const bool visible = m_transitionCaptureTexture.id != 0
      && m_transitionPhase != TransitionPhase::Disabled
      && m_transitionPhase != TransitionPhase::EnterEndpoint
      && m_transitionPhase != TransitionPhase::Stable;
  m_transitionCover->setVisible(visible);
  m_transitionCover->setTexture(m_transitionCaptureTexture.id);
  if (!visible) {
    return;
  }
  m_transitionCover->setTransition(m_transition, m_transitionProgress, m_transitionParams);
}

void LockSurface::cancelTransitionAnimation() {
  if (const auto animation = std::exchange(m_transitionAnimation, 0); animation != 0) {
    m_animations.cancel(animation);
  }
}

void LockSurface::beginEnterAnimation() {
  if (m_transitionPhase != TransitionPhase::Ready) {
    return;
  }

  cancelTransitionAnimation();
  m_transitionPhase = TransitionPhase::Entering;
  m_transitionProgress = 0.0F;
  syncTransitionCover();
  m_transitionAnimation = m_animations.animateTimer(
      0.0F, 1.0F, m_transitionDurationMs, Easing::EaseInOutCubic,
      [this](float progress) {
        m_transitionProgress = progress;
        syncTransitionCover();
      },
      [this] {
        m_transitionAnimation = 0;
        m_transitionProgress = 1.0F;
        m_transitionPhase = TransitionPhase::EnterEndpoint;
        syncTransitionCover();
        requestRedraw();
        notifyTransitionStateChanged();
      },
      this
  );
  requestRedraw();
}

void LockSurface::notifyTransitionStateChanged() {
  if (m_transitionCallback) {
    m_transitionCallback();
  }
}

void LockSurface::prepareFrame(bool needsUpdate, bool needsLayout) {
  auto* context = renderContext();
  if (context == nullptr || width() == 0 || height() == 0) {
    return;
  }

  context->makeCurrent(renderTarget());
  Renderer& renderer = renderTarget().renderer();

  if (m_transitionPhase == TransitionPhase::Cover) {
    if (ensureTransitionCaptureTexture()) {
      UiPhaseScope layoutPhase(UiPhase::Layout);
      layoutCoverOnly(width(), height());
      return;
    }
    m_transitionPhase = TransitionPhase::Disabled;
    m_transitionProgress = 1.0F;
    syncTransitionCover();
  }

  if (m_widgetsHost != nullptr) {
    m_widgetsHost->prepareFrame(*this, needsUpdate, needsLayout);
  }

  if (needsUpdate) {
    UiPhaseScope updatePhase(UiPhase::Update);
    updateCopy();
    syncRegularExtras(renderer);
  }

  if (needsUpdate || needsLayout) {
    UiPhaseScope layoutPhase(UiPhase::Layout);
    layoutScene(width(), height());
  }
}

void LockSurface::layoutScene(std::uint32_t width, std::uint32_t height) {
  if (renderContext() == nullptr) {
    return;
  }
  Renderer& renderer = renderTarget().renderer();

  const auto sw = static_cast<float>(width);
  const auto sh = static_cast<float>(height);

  if (m_blackout) {
    m_root.setSize(sw, sh);
    m_backgroundLayer->setVisible(true);
    m_backgroundLayer->setPosition(0.0F, 0.0F);
    m_backgroundLayer->setSize(sw, sh);
    m_wallpaper->setVisible(false);
    m_tintOverlay->setVisible(false);
    m_backdrop->setPosition(0.0F, 0.0F);
    m_backdrop->setSize(sw, sh);
    m_backdrop->setVisible(true);
    m_backdrop->setStyle(
        RoundedRectStyle{
            .fill = rgba(0.0F, 0.0F, 0.0F, 1.0F),
            .fillMode = FillMode::Solid,
        }
    );
    m_widgetLayer->setVisible(false);
    m_loginPanel->setVisible(false);
    m_passwordField->setVisible(false);
    if (m_passwordRevealButton != nullptr) {
      m_passwordRevealButton->setVisible(false);
    }
    m_loginButton->setVisible(false);
    if (m_infoRow != nullptr) {
      m_infoRow->setVisible(false);
    }
    if (m_sessionRow != nullptr) {
      m_sessionRow->setVisible(false);
    }
    if (m_layoutChip != nullptr) {
      m_layoutChip->setVisible(false);
    }
    if (m_authPanel != nullptr) {
      m_authPanel->setVisible(false);
    }
    setClassicVisible(false);
    layoutTransitionCover();
    syncTransitionCover();
    return;
  }

  applyWallpaperTexture();

  m_backgroundLayer->setVisible(true);
  m_wallpaper->setVisible(true);
  m_widgetLayer->setVisible(true);
  const bool loginVisible = isLoginBoxEnabled();
  const lockscreen_login_box::LoginBoxStyle loginStyle = resolveLoginStyle();
  m_loginPanel->setVisible(loginVisible);
  m_loginContentRow->setVisible(loginVisible);
  m_passwordField->setVisible(loginVisible);
  if (m_passwordRevealButton != nullptr) {
    const bool showReveal = loginVisible && loginStyle.showPasswordReveal;
    m_passwordRevealButton->setVisible(showReveal);
    if (!showReveal) {
      m_passwordField->setPasswordRevealed(false);
      m_passwordRevealButton->setGlyph("eye");
    }
  }
  m_loginButton->setVisible(loginVisible && loginStyle.showLoginButton);

  const bool regular = loginVisible && loginStyle.layout == lockscreen_login_box::LayoutMode::Regular;
  ensureLayoutChipInPasswordRow();
  if (regular && loginStyle.showSessionButtons) {
    rebuildSessionButtons();
  }
  const bool showSession = regular && loginStyle.showSessionButtons && !m_sessionButtons.empty();
  const bool showInfoConfigured = regular && lockscreen_login_box::styleShowsInfoExtras(loginStyle);
  float panelHeight = lockscreen_login_box::defaultPanelHeight(loginStyle.layout, showSession, showInfoConfigured);
  float panelWidth = lockscreen_login_box::defaultPanelWidth(sw, loginStyle.layout);
  float panelX = std::round((sw - panelWidth) * 0.5F);
  float panelY = std::max(Style::spaceLg, sh - panelHeight - 84.0F);
  if (m_config != nullptr) {
    if (const DesktopWidgetState* loginBox = lockscreen_login_box::findForOutput(
            m_config->config().lockscreenWidgets.widgets, m_connection.outputs(), m_outputKey
        );
        loginBox != nullptr) {
      float cx = loginBox->cx;
      float cy = loginBox->cy;
      // Fit height to visible chrome so disabling media/weather/sessions does not leave empty panel space.
      panelHeight = lockscreen_login_box::defaultPanelHeight(loginStyle.layout, showSession, showInfoConfigured);
      panelWidth = lockscreen_login_box::resolvePanelWidth(sw, loginBox->boxWidth, loginStyle.layout);
      panelX = cx - panelWidth * 0.5F;
      panelY = cy - panelHeight * 0.5F;
    }
  }

  panelX = util::clampOrdered(panelX, Style::spaceLg, sw - panelWidth - Style::spaceLg);
  panelY = util::clampOrdered(panelY, Style::spaceLg, sh - panelHeight - Style::spaceLg);

  m_root.setSize(sw, sh);

  m_backgroundLayer->setPosition(0.0F, 0.0F);
  m_backgroundLayer->setSize(sw, sh);

  m_wallpaper->setPosition(0.0F, 0.0F);
  m_wallpaper->setSize(sw, sh);
  m_wallpaper->setFillMode(m_wallpaperFillMode);
  m_wallpaper->setFillColor(m_wallpaperFillColor);

  m_backdrop->setPosition(0.0F, 0.0F);
  m_backdrop->setSize(sw, sh);
  m_backdrop->setVisible(m_wallpaperFillColor.a > 0.0F);
  m_backdrop->setStyle(
      RoundedRectStyle{
          .fill = m_wallpaperFillColor,
          .fillMode = FillMode::Solid,
      }
  );

  if (m_tintOverlay != nullptr) {
    m_tintOverlay->setPosition(0.0F, 0.0F);
    m_tintOverlay->setSize(sw, sh);
    const float tintIntensity = m_tintIntensity;
    const bool showTint = tintIntensity > 0.0F;
    m_tintOverlay->setVisible(showTint);
    if (showTint) {
      m_tintOverlay->setStyle(
          RoundedRectStyle{
              .fill = resolveColorSpec(scaleAlpha(m_tintColor, tintIntensity)),
              .fillMode = FillMode::Solid,
          }
      );
    }
  }

  if (loginVisible && loginStyle.layout == lockscreen_login_box::LayoutMode::Classic) {
    layoutClassic(renderer, sw, sh, loginStyle);
    layoutTransitionCover();
    syncTransitionCover();
    return;
  }
  setClassicVisible(false);

  m_loginPanel->setFill(loginStyle.panelFill);
  m_loginPanel->setBorder(colorForRole(ColorRole::OutlineVariant, loginStyle.panelOpacity), Style::borderWidth);
  m_loginPanel->setStyleRadius(loginStyle.panelRadius);
  m_loginPanel->setSoftness(1.0F);
  m_loginPanel->setClipChildren(true);

  const float contentWidth = std::max(0.0F, panelWidth - 2.0F * Style::spaceLg);

  m_loginPanel->setJustify(regular ? FlexJustify::Start : FlexJustify::Center);

  const bool mediaReady = m_mpris != nullptr && m_mpris->activePlayer().has_value();
  const bool weatherReady = m_weather != nullptr && m_weather->enabled() && m_weather->hasData();
  const auto extras = lockscreen_login_box::resolveInfoExtrasVisibility(regular, loginStyle, mediaReady, weatherReady);
  const bool showMedia = extras.showMedia;
  const bool showWeather = extras.showWeather;
  const bool showInfoExtras = showMedia || showWeather;
  const bool weatherAlone = showWeather && !showMedia;
  const bool mediaAlone = showMedia && !showWeather;
  const float mediaBudget = lockscreen_login_box::infoExtraBudget(contentWidth, showMedia, showWeather);
  const float weatherBudget = lockscreen_login_box::infoExtraBudget(contentWidth, showWeather, showMedia);
  const int maxForecastDays = weatherAlone ? kForecastDayCountAlone : kForecastDayCountPaired;
  // Placeholder until fonts/glyphs are scaled below; recomputed after contentScale.
  int forecastDaysFit = 0;
  const bool showLayoutChip =
      loginVisible && loginStyle.showKeyboardLayout && m_layoutChip != nullptr && m_layoutChip->visible();

  const lockscreen_login_box::RegularRowHeights rows = regular
      ? lockscreen_login_box::regularRowHeights(panelHeight, showSession, showInfoExtras)
      : lockscreen_login_box::RegularRowHeights{};
  const float contentScale = regular ? rows.scale : 1.0F;
  m_regularContentScale = contentScale;
  const float captionSize = Style::fontSizeCaption * contentScale;
  const float bodySize = Style::fontSizeBody * contentScale;
  const float mediaArtSize = kMediaArtSize * contentScale;
  const float weatherGlyphSize = kWeatherGlyphSize * contentScale;
  const float forecastGlyphSize = kForecastGlyphSize * contentScale;
  const float sessionGlyphSize = 16.0F * contentScale;

  forecastDaysFit = showWeather
      ? fitForecastDays(renderer, weatherBudget, weatherGlyphSize, forecastGlyphSize, captionSize, maxForecastDays)
      : 0;
  const bool showForecast = forecastDaysFit > 0;
  const float forecastWidth =
      showForecast ? forecastBlockWidth(renderer, forecastDaysFit, forecastGlyphSize, captionSize) : 0.0F;

  if (m_mediaArt != nullptr) {
    m_mediaArt->setSize(mediaArtSize, mediaArtSize);
    m_mediaArt->setRadius(mediaArtSize * 0.5F);
  }
  if (m_mediaFallbackGlyph != nullptr) {
    m_mediaFallbackGlyph->setGlyphSize(18.0F * contentScale);
  }
  if (m_mediaTitle != nullptr) {
    m_mediaTitle->setFontSize(bodySize);
  }
  if (m_mediaArtist != nullptr) {
    m_mediaArtist->setFontSize(captionSize);
  }

  const float mediaButtonSize = 24.0F * contentScale;
  const float mediaGlyphSize = 14.0F * contentScale;
  const float mediaButtonPadding = 4.0F * contentScale;
  const float mediaControlsGap = 2.0F * contentScale;

  if (m_mediaControls != nullptr) {
    m_mediaControls->setGap(mediaControlsGap);
  }
  for (Button* button : {m_mediaPrevButton, m_mediaPlayPauseButton, m_mediaNextButton}) {
    if (button == nullptr) {
      continue;
    }
    button->setMinWidth(mediaButtonSize);
    button->setMinHeight(mediaButtonSize);
    button->setGlyphSize(mediaGlyphSize);
    button->setPadding(mediaButtonPadding);
    button->setStyleRadius(Style::radiusSm, contentScale);
  }

  if (m_mediaBlock != nullptr) {
    m_mediaBlock->setVisible(showMedia);
    m_mediaBlock->setMaxWidth(mediaBudget);
    m_mediaBlock->setFlexGrow(showMedia ? 1.0F : 0.0F);
    m_mediaBlock->setJustify(mediaAlone ? FlexJustify::Center : FlexJustify::Start);
  }
  if (m_weatherBlock != nullptr) {
    m_weatherBlock->setVisible(showWeather);
    m_weatherBlock->setMaxWidth(weatherBudget);
    m_weatherBlock->setFlexGrow(showWeather ? 1.0F : 0.0F);
    m_weatherBlock->setJustify(weatherAlone ? FlexJustify::Center : FlexJustify::End);
  }
  if (m_forecastRow != nullptr) {
    m_forecastRow->setVisible(showForecast);
  }
  for (std::size_t i = 0; i < m_forecastColumns.size(); ++i) {
    auto& column = m_forecastColumns[i];
    if (column.column == nullptr) {
      continue;
    }
    if (!showForecast || i >= static_cast<std::size_t>(forecastDaysFit)) {
      column.column->setVisible(false);
      continue;
    }
    // Re-show columns that sync filled but a prior narrower layout hid.
    if (column.day != nullptr && !column.day->text().empty()) {
      column.column->setVisible(true);
    }
  }
  if (m_weatherGlyph != nullptr) {
    m_weatherGlyph->setGlyphSize(weatherGlyphSize);
  }
  if (m_weatherTemp != nullptr) {
    m_weatherTemp->setFontSize(bodySize);
  }
  if (m_weatherMeta != nullptr) {
    m_weatherMeta->setFontSize(captionSize);
  }
  for (auto& column : m_forecastColumns) {
    if (column.day != nullptr) {
      column.day->setFontSize(captionSize);
    }
    if (column.glyph != nullptr) {
      column.glyph->setGlyphSize(forecastGlyphSize);
    }
    if (column.temps != nullptr) {
      column.temps->setFontSize(captionSize);
    }
  }

  const bool showControls = m_mediaControls != nullptr && m_mediaControls->visible();
  const float controlsWidth = showControls ? (3.0F * mediaButtonSize + 2.0F * mediaControlsGap + Style::spaceSm) : 0.0F;
  const float mediaTextMax = std::max(48.0F, mediaBudget - mediaArtSize - Style::spaceSm - controlsWidth);
  if (m_mediaTitle != nullptr) {
    m_mediaTitle->setMaxWidth(mediaTextMax);
    m_mediaTitle->setEllipsize(TextEllipsize::End);
    m_mediaTitle->setAutoScroll(false);
  }
  if (m_mediaArtist != nullptr) {
    m_mediaArtist->setMaxWidth(mediaTextMax);
    m_mediaArtist->setEllipsize(TextEllipsize::End);
  }

  // Reserve measured forecast width so current weather + forecast never overflow the half-row.
  const float weatherTextMax = showForecast
      ? std::max(
            kWeatherCurrentMinText, weatherBudget - weatherGlyphSize - Style::spaceSm - Style::spaceMd - forecastWidth
        )
      : std::max(kWeatherCurrentMinText, weatherBudget - weatherGlyphSize - Style::spaceSm);
  if (m_weatherTemp != nullptr) {
    m_weatherTemp->setMaxWidth(weatherTextMax);
    m_weatherTemp->setEllipsize(TextEllipsize::End);
  }
  if (m_weatherMeta != nullptr) {
    m_weatherMeta->setMaxWidth(weatherTextMax);
    m_weatherMeta->setEllipsize(TextEllipsize::End);
    m_weatherMeta->setVisible(showWeather && weatherBudget >= 160.0F && !m_weatherMeta->text().empty());
  }

  // Scale info / status / password / session by the same factor so extra panel
  // height is shared, not absorbed only by session buttons.
  if (m_infoRow != nullptr) {
    m_infoRow->setVisible(regular && showInfoExtras);
    m_infoRow->setMaxWidth(contentWidth);
    m_infoRow->setMinHeight(regular && showInfoExtras ? rows.info : 0.0F);
    m_infoRow->setMaxHeight(regular && showInfoExtras ? rows.info : 0.0F);
    m_infoRow->setFlexGrow(0.0F);
    m_infoRow->setJustify((mediaAlone || weatherAlone) ? FlexJustify::Center : FlexJustify::Start);
  }

  const float controlHeight = regular ? rows.password : Style::controlHeight;
  m_loginContentRow->setMinHeight(controlHeight);
  m_loginContentRow->setMaxHeight(controlHeight);
  m_loginContentRow->setMaxWidth(contentWidth);
  m_loginContentRow->setFlexGrow(0.0F);

  if (m_sessionRow != nullptr) {
    m_sessionRow->setVisible(showSession);
    m_sessionRow->setMaxWidth(contentWidth);
    m_sessionRow->setMinHeight(showSession ? rows.session : 0.0F);
    m_sessionRow->setMaxHeight(showSession ? rows.session : 0.0F);
    m_sessionRow->setFlexGrow(0.0F);
    if (showSession) {
      const float gaps = Style::spaceSm * static_cast<float>(std::max<std::size_t>(1, m_sessionButtons.size()) - 1);
      const float buttonMaxWidth = m_sessionButtons.empty()
          ? contentWidth
          : std::max(48.0F, (contentWidth - gaps) / static_cast<float>(m_sessionButtons.size()));
      for (Button* button : m_sessionButtons) {
        if (button == nullptr) {
          continue;
        }
        button->setMaxWidth(buttonMaxWidth);
        button->setMinHeight(0.0F);
        button->setMaxHeight(0.0F);
        button->setFillHeight(true);
        button->setGlyphSize(sessionGlyphSize);
        button->setFontSize(captionSize);
        button->setStyleRadius(loginStyle.inputRadius);
      }
    }
  }

  if (showLayoutChip) {
    m_layoutChip->setStyleRadius(loginStyle.inputRadius);
    m_layoutChip->setMaxWidth(kLayoutChipMaxWidth);
    m_layoutChip->setFontSize(captionSize);
    m_layoutChip->setGlyphSize(captionSize);
    m_layoutChip->setMinHeight(controlHeight);
    m_layoutChip->setMaxHeight(controlHeight);
  }

  m_passwordField->setSurfaceOpacity(loginStyle.inputOpacity);
  m_passwordField->setFrameRadius(loginStyle.inputRadius);
  m_passwordField->setTextAlign(loginStyle.centerPasswordText ? TextAlign::Center : TextAlign::Start);
  m_passwordField->setControlHeight(controlHeight);
  m_passwordField->setFontSize(bodySize);

  const bool showLoginButton = loginVisible && loginStyle.showLoginButton;
  m_loginButton->setVisible(showLoginButton);
  if (showLoginButton) {
    m_loginButton->setStyleRadius(loginStyle.inputRadius);
    m_loginButton->setSize(controlHeight, controlHeight);
    m_loginButton->setGlyphSize(sessionGlyphSize);
  }

  if (m_passwordRevealButton != nullptr) {
    m_passwordRevealButton->setStyleRadius(loginStyle.inputRadius);
    m_passwordRevealButton->setSize(controlHeight, controlHeight);
    m_passwordRevealButton->setGlyphSize(sessionGlyphSize);
  }

  m_loginPanel->arrange(renderer, LayoutRect{panelX, panelY, panelWidth, panelHeight});

  // Auth panel: sibling above/below the login box (flips below when near the top edge).
  if (m_authPanel != nullptr && m_authLabel != nullptr) {
    bool statusError = false;
    const std::string authText = resolveStatusText(loginStyle, statusError);
    const bool showAuth = m_locked && !m_blackout && loginVisible && !authText.empty();
    m_authPanel->setVisible(showAuth);
    m_authLabel->setVisible(showAuth);
    if (showAuth) {
      m_authLabel->setText(authText);
      m_authLabel->setColor(colorSpecFromRole(statusError ? ColorRole::Error : ColorRole::OnSurfaceVariant));
      const float authFontSize = captionSize + (regular ? contentScale : 1.0F);
      m_authLabel->setFontSize(authFontSize);
      m_authLabel->setEllipsize(TextEllipsize::End);

      const float authPadV = Style::spaceMd * (regular ? contentScale : 1.0F);
      const float authPadH = Style::spaceMd * (regular ? contentScale : 1.0F);
      const float authW = panelWidth;
      const float authH = authPadV * 2.0F + authFontSize;
      const float labelMaxW = std::max(0.0F, authW - authPadH * 2.0F);

      m_authPanel->setPadding(authPadV, authPadH);
      m_authPanel->setFill(loginStyle.panelFill);
      m_authPanel->setBorder(colorForRole(ColorRole::OutlineVariant, loginStyle.panelOpacity), Style::borderWidth);
      m_authPanel->setStyleRadius(loginStyle.panelRadius);
      m_authPanel->setSoftness(1.0F);
      m_authPanel->setMinWidth(authW);
      m_authPanel->setMaxWidth(authW);
      m_authPanel->setMinHeight(authH);
      m_authPanel->setMaxHeight(authH);
      m_authLabel->setMaxWidth(labelMaxW);

      const float authGap = Style::spaceSm;
      const float authX = panelX;
      const float authYAbove = panelY - authGap - authH;
      const float authYBelow = panelY + panelHeight + authGap;
      const float authY = (authYAbove >= Style::spaceLg) ? authYAbove : authYBelow;
      m_authPanel->arrange(renderer, LayoutRect{authX, authY, authW, authH});
    }
  }
  layoutTransitionCover();
  syncTransitionCover();
}

void LockSurface::setClassicVisible(bool visible) {
  if (m_classicHeader != nullptr) {
    m_classicHeader->setVisible(visible);
  }
  if (m_classicClockRow != nullptr) {
    m_classicClockRow->setVisible(visible);
  }
  if (m_classicSessionRow != nullptr) {
    m_classicSessionRow->setVisible(visible);
  }
  if (visible == m_classicActive) {
    return;
  }
  m_classicActive = visible;
  // Undo the classic overrides on the shared login panel and password row.
  if (!visible) {
    m_loginPanel->setAlign(FlexAlign::Stretch);
    m_loginPanel->setGap(Style::spaceSm);
    m_loginPanel->setPadding(Style::spaceLg, Style::spaceLg);
    if (m_loginButton != nullptr) {
      m_loginButton->setGlyph("check");
    }
    m_loginContentRow->setMinWidth(0.0F);
    if (m_authLabel != nullptr) {
      m_authLabel->setShadow(rgba(0.0F, 0.0F, 0.0F, 0.0F), 0.0F, 0.0F);
    }
  }
}

void LockSurface::updateClassicClock() {
  if (m_classicHours == nullptr || m_classicMinutes == nullptr || m_classicDate == nullptr) {
    return;
  }
  const std::time_t now = std::time(nullptr);
  std::tm tm{};
  localtime_r(&now, &tm);
  m_classicDate->setText(formatStrftime("%a %-d. %b", tm));
  m_classicHours->setText(formatStrftime("%H", tm));
  m_classicMinutes->setText(formatStrftime("%M", tm));
}

void LockSurface::scheduleClassicClockTick() {
  // Fire just after the next minute boundary, then re-arm.
  const auto now = std::chrono::system_clock::now();
  const auto nextMinute = std::chrono::ceil<std::chrono::minutes>(now + std::chrono::milliseconds(1));
  const auto delay = std::chrono::duration_cast<std::chrono::milliseconds>(nextMinute - now) + std::chrono::milliseconds(50);
  m_classicClockTimer.start(delay, [this] {
    if (!m_locked) {
      return;
    }
    if (m_classicActive) {
      requestUpdate();
    }
    scheduleClassicClockTick();
  });
}

void LockSurface::rebuildClassicSessionButtons() {
  if (m_classicSessionRow == nullptr) {
    return;
  }
  auto actions = resolveSessionActions();
  // Sleep / Restart / Shut Down like a classic login window; anything else only if none of those are configured.
  std::vector<SessionPanelActionConfig> picked;
  std::ranges::copy_if(actions, std::back_inserter(picked), [](const SessionPanelActionConfig& action) {
    return isClassicSessionAction(action.action);
  });
  if (!picked.empty()) {
    actions = std::move(picked);
  }

  std::vector<std::string> keys;
  keys.reserve(actions.size());
  for (const auto& action : actions) {
    keys.push_back(action.action + "|" + action.label.value_or("") + "|" + action.glyph.value_or(""));
  }
  if (keys == m_lastClassicSessionKeys && !m_classicSessionButtons.empty()) {
    return;
  }
  m_lastClassicSessionKeys = std::move(keys);

  while (!m_classicSessionRow->children().empty()) {
    m_classicSessionRow->removeChild(m_classicSessionRow->children().front().get());
  }
  m_classicSessionButtons.clear();
  if (m_sessionActions == nullptr) {
    return;
  }

  for (const auto& cfg : actions) {
    const std::string_view labelKey =
        cfg.action == "lock_and_suspend" ? session_action::labelKey("suspend") : session_action::labelKey(cfg.action);
    const std::string labelText = cfg.label.has_value() && !cfg.label->empty() ? *cfg.label : i18n::tr(labelKey);
    const bool isSleep = cfg.action == "suspend" || cfg.action == "lock_and_suspend";
    const std::string glyph = cfg.glyph.has_value() && !cfg.glyph->empty()
        ? *cfg.glyph
        : (isSleep ? std::string("moon") : std::string(session_action::defaultGlyph(cfg.action)));

    auto item = ui::flex(
        FlexDirection::Vertical,
        {
            .align = FlexAlign::Center,
            .justify = FlexJustify::Start,
            .gap = Style::spaceSm,
            .widthPolicy = FlexSizePolicy::Content,
            .heightPolicy = FlexSizePolicy::Content,
        }
    );
    auto button = ui::button({
        .glyph = glyph,
        .glyphSize = kClassicSessionGlyph,
        .contentAlign = ButtonContentAlign::Center,
        .variant = ButtonVariant::Ghost,
        .customPalette = classicRingPalette(),
        .minWidth = kClassicSessionCircle,
        .minHeight = kClassicSessionCircle,
        .maxWidth = kClassicSessionCircle,
        .maxHeight = kClassicSessionCircle,
        .padding = 0.0F,
        .radius = kClassicSessionCircle * 0.5F,
        .width = kClassicSessionCircle,
        .height = kClassicSessionCircle,
        .onClick =
            [this, cfg] {
              if (m_sessionActions != nullptr) {
                m_sessionActions->invoke(cfg);
              }
            },
        .configure = [](Button& control) { control.setZIndex(3); },
    });
    m_classicSessionButtons.push_back(button.get());
    item->addChild(std::move(button));
    item->addChild(ui::label({
        .text = labelText,
        .fontSize = kClassicSessionLabelSize,
        .color = colorSpecFromRole(ColorRole::OnSurface),
        .maxLines = 1,
        .textAlign = TextAlign::Center,
        .configure = [](Label& label) { label.setShadow(rgba(0.0F, 0.0F, 0.0F, 0.35F), 0.0F, 1.0F); },
    }));
    m_classicSessionRow->addChild(std::move(item));
  }
}

void LockSurface::layoutClassic(
    Renderer& renderer, float sw, float sh, const lockscreen_login_box::LoginBoxStyle& style
) {
  setClassicVisible(true);
  if (m_infoRow != nullptr) {
    m_infoRow->setVisible(false);
  }
  if (m_sessionRow != nullptr) {
    m_sessionRow->setVisible(false);
  }

  // Avatar + name.
  const std::string avatarPath = classicAvatarPath(m_config);
  if (avatarPath != m_classicAvatarPath) {
    m_classicAvatarPath = avatarPath;
    if (!avatarPath.empty()) {
      m_classicAvatar->setSourceFile(
          renderer, avatarPath,
          {.targetSize = static_cast<int>(kClassicAvatarSize * 2.0F), .mipmap = true, .centerSquareCrop = true}
      );
    } else {
      m_classicAvatar->clear(renderer);
    }
  }
  const ImageLoadState avatarState = m_classicAvatar->loadState();
  const bool hasAvatar = avatarState == ImageLoadState::Loading || avatarState == ImageLoadState::Ready;
  m_classicAvatar->setVisible(hasAvatar);
  m_classicAvatarFallback->setVisible(!hasAvatar);
  if (m_classicName->text().empty()) {
    m_classicName->setText(classicDisplayName(m_user));
  }

  // Password row: a translucent pill with round buttons beside it.
  const float fieldH = kClassicFieldHeight;
  const float pill = fieldH * 0.5F;
  const bool showLoginButton = style.showLoginButton && m_loginButton->visible();
  const bool showReveal = m_passwordRevealButton != nullptr && m_passwordRevealButton->visible();
  const bool showChip = style.showKeyboardLayout && m_layoutChip != nullptr && m_layoutChip->visible();
  float rowW = kClassicFieldWidth;
  if (showLoginButton) {
    rowW += fieldH + Style::spaceSm;
  }
  if (showReveal) {
    rowW += fieldH + Style::spaceSm;
  }
  if (showChip) {
    rowW += kLayoutChipMaxWidth + Style::spaceSm;
  }

  m_loginContentRow->setMinHeight(fieldH);
  m_loginContentRow->setMaxHeight(fieldH);
  m_loginContentRow->setMinWidth(rowW);
  m_loginContentRow->setMaxWidth(rowW);
  m_loginContentRow->setFlexGrow(0.0F);

  m_passwordField->setSurfaceOpacity(0.35F * style.inputOpacity);
  m_passwordField->setFrameRadius(pill);
  m_passwordField->setTextAlign(style.centerPasswordText ? TextAlign::Center : TextAlign::Start);
  m_passwordField->setControlHeight(fieldH);
  m_passwordField->setFontSize(Style::fontSizeBody);

  if (showLoginButton) {
    m_loginButton->setGlyph("arrow-right");
    m_loginButton->setSize(fieldH, fieldH);
    m_loginButton->setRadius(pill);
    m_loginButton->setGlyphSize(18.0F);
  }
  if (showReveal) {
    m_passwordRevealButton->setSize(fieldH, fieldH);
    m_passwordRevealButton->setRadius(pill);
    m_passwordRevealButton->setGlyphSize(16.0F);
  }
  if (showChip) {
    m_layoutChip->setRadius(pill);
    m_layoutChip->setMaxWidth(kLayoutChipMaxWidth);
    m_layoutChip->setMinHeight(fieldH);
    m_layoutChip->setMaxHeight(fieldH);
  }

  m_loginPanel->setFill(rgba(0.0F, 0.0F, 0.0F, 0.0F));
  m_loginPanel->clearBorder();
  m_loginPanel->setPadding(0.0F);
  m_loginPanel->setAlign(FlexAlign::Center);
  m_loginPanel->setJustify(FlexJustify::Start);
  m_loginPanel->setGap(Style::spaceLg);
  m_loginPanel->setClipChildren(false);
  m_classicName->setMaxWidth(std::max(rowW, 360.0F));
  m_classicName->setEllipsize(TextEllipsize::End);

  const float panelW = std::max(rowW, 360.0F);
  const float headerH = m_classicHeader->measure(renderer, LayoutConstraints::available(panelW, sh)).height;
  const float panelH = headerH + Style::spaceLg + fieldH;
  // The password field sits on the vertical centre; avatar and name stack above it.
  const float panelX = std::round((sw - panelW) * 0.5F);
  const float panelY = std::round(std::max(Style::spaceLg, sh * 0.5F - (panelH - fieldH * 0.5F)));
  m_loginPanel->arrange(renderer, LayoutRect{panelX, panelY, panelW, panelH});

  // Status line under the field, without a card.
  if (m_authPanel != nullptr && m_authLabel != nullptr) {
    bool statusError = false;
    const std::string authText = resolveStatusText(style, statusError);
    const bool showAuth = m_locked && !authText.empty();
    m_authPanel->setVisible(showAuth);
    m_authLabel->setVisible(showAuth);
    if (showAuth) {
      const float fontSize = Style::fontSizeBody;
      const float authW = std::min(sw - 2.0F * Style::spaceLg, 520.0F);
      const float authH = fontSize + 2.0F * Style::spaceSm;
      m_authLabel->setText(authText);
      m_authLabel->setColor(colorSpecFromRole(statusError ? ColorRole::Error : ColorRole::OnSurface));
      m_authLabel->setFontSize(fontSize);
      m_authLabel->setEllipsize(TextEllipsize::End);
      m_authLabel->setMaxWidth(authW);
      m_authLabel->setShadow(rgba(0.0F, 0.0F, 0.0F, 0.35F), 0.0F, 1.0F);
      m_authPanel->setFill(rgba(0.0F, 0.0F, 0.0F, 0.0F));
      m_authPanel->clearBorder();
      m_authPanel->setPadding(Style::spaceSm, 0.0F);
      m_authPanel->setMinWidth(authW);
      m_authPanel->setMaxWidth(authW);
      m_authPanel->setMinHeight(authH);
      m_authPanel->setMaxHeight(authH);
      m_authPanel->arrange(
          renderer, LayoutRect{std::round((sw - authW) * 0.5F), panelY + panelH + Style::spaceMd, authW, authH}
      );
    }
  }

  // Clock, top-right.
  updateClassicClock();
  const float margin = Style::spaceLg;
  const LayoutSize clockSize = m_classicClockRow->measure(renderer, LayoutConstraints::unconstrained());
  m_classicClockRow->arrange(
      renderer, LayoutRect{sw - margin - clockSize.width, margin, clockSize.width, clockSize.height}
  );

  // Session buttons along the bottom.
  if (style.showSessionButtons) {
    rebuildClassicSessionButtons();
  }
  const bool showSession = style.showSessionButtons && !m_classicSessionButtons.empty();
  m_classicSessionRow->setVisible(showSession);
  if (showSession) {
    for (Button* button : m_classicSessionButtons) {
      button->setEnabled(!m_authenticating);
    }
    const LayoutSize rowSize = m_classicSessionRow->measure(renderer, LayoutConstraints::unconstrained());
    const float rowY = std::round(sh - rowSize.height - std::max(Style::spaceLg, sh * 0.09F));
    m_classicSessionRow->arrange(
        renderer, LayoutRect{std::round((sw - rowSize.width) * 0.5F), rowY, rowSize.width, rowSize.height}
    );
  }
}

void LockSurface::updateCopy() {
  m_passwordField->setValue(m_password);
  m_passwordField->setEnabled(!m_authenticating);
  if (m_passwordRevealButton != nullptr) {
    m_passwordRevealButton->setEnabled(!m_authenticating);
  }
  if (m_loginButton != nullptr) {
    m_loginButton->setEnabled(!m_authenticating);
  }
  for (Button* button : m_sessionButtons) {
    if (button != nullptr) {
      button->setEnabled(!m_authenticating);
    }
  }

  const lockscreen_login_box::LoginBoxStyle style = resolveLoginStyle();

  if (m_authPanel != nullptr && m_authLabel != nullptr) {
    bool isError = false;
    const std::string text = resolveStatusText(style, isError);
    const bool show = m_locked && !m_blackout && !text.empty() && isLoginBoxEnabled();
    m_authPanel->setVisible(show);
    m_authLabel->setVisible(show);
    if (show) {
      m_authLabel->setText(text);
      m_authLabel->setColor(colorSpecFromRole(isError ? ColorRole::Error : ColorRole::OnSurfaceVariant));
    }
  }

  if (m_layoutChip != nullptr) {
    const bool show =
        m_locked && !m_blackout && style.showKeyboardLayout && m_hasMultipleLayouts && isLoginBoxEnabled();
    m_layoutChip->setVisible(show);
    if (show) {
      m_layoutChip->setGlyph("keyboard");
      m_layoutChip->setText(m_layoutLabel.empty() ? "—" : m_layoutLabel);
      m_layoutChip->setEnabled(m_layoutSwitchable);
    }
  }
}

std::vector<SessionPanelActionConfig> LockSurface::resolveSessionActions() const {
  const std::vector<SessionPanelActionConfig> src =
      m_config != nullptr ? m_config->config().shell.session.actions : defaultSessionPanelActions();
  return lockscreen::resolveSessionActions(src, defaultSessionPanelActions());
}

void LockSurface::ensureLayoutChipInPasswordRow() {
  if (m_layoutChip == nullptr || m_loginContentRow == nullptr || m_passwordField == nullptr) {
    return;
  }
  if (m_layoutChip->parent() == m_loginContentRow) {
    // Keep the keyboard chip before the password field.
    const auto& children = m_loginContentRow->children();
    if (!children.empty() && children.front().get() == m_layoutChip) {
      return;
    }
  }

  Node* currentParent = m_layoutChip->parent();
  if (currentParent == nullptr) {
    return;
  }

  std::unique_ptr<Node> owned = currentParent->removeChild(m_layoutChip);
  if (owned == nullptr) {
    return;
  }

  std::unique_ptr<Node> password;
  std::unique_ptr<Node> loginButton;
  if (m_passwordField->parent() == m_loginContentRow) {
    password = m_loginContentRow->removeChild(m_passwordField);
  }
  if (m_loginButton != nullptr && m_loginButton->parent() == m_loginContentRow) {
    loginButton = m_loginContentRow->removeChild(m_loginButton);
  }

  m_loginContentRow->addChild(std::move(owned));
  if (password != nullptr) {
    m_loginContentRow->addChild(std::move(password));
  }
  if (loginButton != nullptr) {
    m_loginContentRow->addChild(std::move(loginButton));
  }
}

void LockSurface::rebuildSessionButtons() {
  if (m_sessionRow == nullptr) {
    return;
  }

  const auto actions = resolveSessionActions();
  const bool showShortcuts = m_config == nullptr || m_config->config().shell.session.showShortcuts;
  std::vector<std::string> badges;
  badges.reserve(actions.size());
  std::vector<std::string> keys;
  keys.reserve(actions.size());
  for (const auto& action : actions) {
    badges.push_back(
        showShortcuts && action.lockscreenShortcut.has_value() ? keyChordDisplayLabel(*action.lockscreenShortcut)
                                                               : std::string{}
    );
    keys.push_back(
        action.action + "|" + (action.label.value_or("")) + "|" + (action.glyph.value_or("")) + "|" + badges.back()
    );
  }
  if (keys == m_lastSessionActionKeys && !m_sessionButtons.empty()) {
    return;
  }
  m_lastSessionActionKeys = std::move(keys);

  while (!m_sessionRow->children().empty()) {
    m_sessionRow->removeChild(m_sessionRow->children().front().get());
  }
  m_sessionButtons.clear();

  if (m_sessionActions == nullptr) {
    return;
  }

  for (std::size_t i = 0; i < actions.size(); ++i) {
    const auto& cfg = actions[i];
    const std::string_view labelKey =
        cfg.action == "lock_and_suspend" ? session_action::labelKey("suspend") : session_action::labelKey(cfg.action);
    const std::string labelText = cfg.label.has_value() && !cfg.label->empty() ? *cfg.label : i18n::tr(labelKey);
    auto button = ui::button({
        .out = nullptr,
        .text = labelText,
        .glyph = cfg.glyph.has_value() && !cfg.glyph->empty() ? *cfg.glyph : session_action::defaultGlyph(cfg.action),
        .fontSize = Style::fontSizeCaption,
        .glyphSize = 16.0F,
        .contentAlign = ButtonContentAlign::Center,
        .variant = lockscreenSessionVariant(cfg.variant),
        .minHeight = 0.0F,
        .maxHeight = 0.0F,
        .paddingV = Style::spaceXs,
        .paddingH = Style::spaceSm,
        .gap = Style::spaceXs,
        .styleRadius = Style::radiusMd,
        .styleRadiusScale = 1.0F,
        .flexGrow = 1.0F,
        .onClick =
            [this, cfg] {
              if (m_sessionActions != nullptr) {
                m_sessionActions->invoke(cfg);
              }
            },
        .configure =
            [hint = badges[i]](Button& control) {
              control.setDirection(FlexDirection::Horizontal);
              control.setAlign(FlexAlign::Center);
              control.setJustify(FlexJustify::Center);
              control.setFillHeight(true);
              // An inline trailing hint, not the corner badge: these buttons are too
              // compact for an overlay, which would cover the centered label.
              if (!hint.empty()) {
                auto hintLabel = std::make_unique<Label>();
                hintLabel->setText(hint);
                hintLabel->setFontSize(Style::fontSizeCaption * 0.85F);
                hintLabel->setOpacity(0.6F);
                control.addChild(std::move(hintLabel));
              }
            },
    });
    m_sessionButtons.push_back(button.get());
    m_sessionRow->addChild(std::move(button));
  }
}

void LockSurface::syncRegularExtras(Renderer& renderer) {
  const lockscreen_login_box::LoginBoxStyle style = resolveLoginStyle();
  const bool regular =
      m_locked && !m_blackout && isLoginBoxEnabled() && style.layout == lockscreen_login_box::LayoutMode::Regular;
  const bool mediaReady = m_mpris != nullptr && m_mpris->activePlayer().has_value();
  const bool weatherReady = m_weather != nullptr && m_weather->enabled() && m_weather->hasData();
  const auto extras = lockscreen_login_box::resolveInfoExtrasVisibility(regular, style, mediaReady, weatherReady);

  if (m_mediaBlock != nullptr && extras.showMedia && m_mediaTitle != nullptr && m_mediaArtist != nullptr) {
    const auto active = m_mpris != nullptr ? m_mpris->activePlayer() : std::nullopt;
    std::string title;
    std::string artist;
    std::string artUrl;
    if (active.has_value()) {
      title = active->title;
      artist = mpris::joinArtists(active->artists);
      artUrl = mpris::effectiveArtUrl(*active);
    }
    if (title.empty()) {
      title = i18n::tr("desktop-widgets.media.nothing-playing");
    }
    const bool titleChanged = title != m_lastMediaTitle;
    const bool artistChanged = artist != m_lastMediaArtist;
    const bool artChanged = artUrl != m_lastArtUrl;
    if (titleChanged) {
      m_lastMediaTitle = title;
      m_mediaTitle->setText(title);
    }
    if (artistChanged) {
      m_lastMediaArtist = artist;
      m_mediaArtist->setText(artist);
      m_mediaArtist->setVisible(!artist.empty());
    }
    if (artChanged && m_mediaArt != nullptr) {
      const int targetPx = static_cast<int>(std::round(kMediaArtSize * std::max(1.0F, m_regularContentScale)));
      std::string artPath;
      if (!artUrl.empty()) {
        artPath = mpris::resolveArtworkSource(
            m_httpClient, m_pendingArtDownloads, artUrl, [this] { requestUpdate(); }, m_aliveGuard
        );
      }
      if (!artPath.empty()) {
        m_mediaArt->setSourceFile(
            renderer, artPath, {.targetSize = targetPx, .mipmap = true, .centerSquareCrop = true}
        );
      } else {
        m_mediaArt->clear(renderer);
      }
      // An unresolved remote URL stays unlatched so the next update retries once its download lands.
      m_lastArtUrl = artUrl.empty() || !artPath.empty() ? artUrl : std::string{};
    }
    if (m_mediaArt != nullptr) {
      // The disc fallback stands in only when there is no art or its decode failed, not while it loads.
      const ImageLoadState artState = m_mediaArt->loadState();
      const bool hasArt = artState == ImageLoadState::Loading || artState == ImageLoadState::Ready;
      m_mediaArt->setVisible(hasArt);
      if (m_mediaFallbackGlyph != nullptr) {
        m_mediaFallbackGlyph->setVisible(!hasArt);
      }
    }

    const bool hasActive = active.has_value();
    const bool showControls = hasActive && style.showMediaControls;
    if (m_mediaControls != nullptr) {
      m_mediaControls->setVisible(showControls);
    }
    if (showControls) {
      if (m_mediaPrevButton != nullptr) {
        m_mediaPrevButton->setEnabled(active->canGoPrevious);
      }
      if (m_mediaNextButton != nullptr) {
        m_mediaNextButton->setEnabled(active->canGoNext);
      }
      if (m_mediaPlayPauseButton != nullptr) {
        m_mediaPlayPauseButton->setEnabled(active->canPlay || active->canPause);
        m_mediaPlayPauseButton->setGlyph(active->playbackStatus == "Playing" ? "media-pause" : "media-play");
      }
    }
  }

  if (m_mediaControls != nullptr && (!extras.showMedia || !mediaReady || !style.showMediaControls)) {
    m_mediaControls->setVisible(false);
  }

  if (m_weatherBlock != nullptr) {
    // Visibility/budgets are owned by layout; only push content when shown.
    if (extras.showWeather && m_weatherGlyph != nullptr && m_weatherTemp != nullptr && m_weatherMeta != nullptr) {
      std::string fingerprint;
      std::string glyphName = "weather-cloud";
      std::string tempText = "--";
      std::string metaText;
      std::vector<std::tuple<std::string, std::string, std::string>> forecast;

      if (weatherReady) {
        const auto& snapshot = m_weather->snapshot();
        glyphName = WeatherService::glyphForCode(snapshot.current.weatherCode, snapshot.current.isDay);
        const int temp = static_cast<int>(std::lround(m_weather->displayTemperature(snapshot.current.temperatureC)));
        tempText = std::format("{}{}", temp, m_weather->displayTemperatureUnit());
        const bool imperial = m_weather->useImperial();
        const double wind = imperial ? snapshot.current.windSpeedKmh * 0.621371 : snapshot.current.windSpeedKmh;
        const char* windUnit = imperial
            ? "mph"
            : (snapshot.currentUnits.windSpeed.empty() ? "km/h" : snapshot.currentUnits.windSpeed.c_str());
        metaText = std::format("{} {}", static_cast<int>(std::lround(wind)), windUnit);
        const bool showLocation = m_config == nullptr || m_config->config().shell.showLocation;
        if (showLocation && !snapshot.locationName.empty()) {
          metaText = std::format("{} · {}", metaText, snapshot.locationName);
        }

        const bool weatherAlone = extras.showWeather && !extras.showMedia;
        const int forecastDayCount = weatherAlone ? kForecastDayCountAlone : kForecastDayCountPaired;
        const bool firstForecastIsToday = !snapshot.forecastDays.empty()
            && snapshot.forecastDays.front().dateIso == todayIso(snapshot.utcOffsetSeconds);
        const std::size_t forecastStart = firstForecastIsToday ? 1 : 0;
        for (int i = 0; i < forecastDayCount; ++i) {
          const std::size_t dayIndex = forecastStart + static_cast<std::size_t>(i);
          if (dayIndex >= snapshot.forecastDays.size()) {
            break;
          }
          const auto& day = snapshot.forecastDays[dayIndex];
          forecast.emplace_back(
              weekdayAbbrev(day.dateIso), WeatherService::glyphForCode(day.weatherCode, true),
              std::format(
                  "{}°/{}°", static_cast<int>(std::lround(m_weather->displayTemperature(day.temperatureMinC))),
                  static_cast<int>(std::lround(m_weather->displayTemperature(day.temperatureMaxC)))
              )
          );
        }
        fingerprint = std::format(
            "{}|{}|{}|{}|{}|{}", glyphName, tempText, metaText, forecast.size(), showLocation, weatherAlone
        );
      } else {
        fingerprint = "nodata";
      }

      if (fingerprint != m_lastWeatherFingerprint) {
        m_lastWeatherFingerprint = fingerprint;
        m_weatherGlyph->setGlyph(glyphName);
        m_weatherTemp->setText(tempText);
        m_weatherMeta->setText(metaText);
        m_weatherMeta->setVisible(!metaText.empty());
        for (std::size_t i = 0; i < m_forecastColumns.size(); ++i) {
          auto& column = m_forecastColumns[i];
          const bool visible = i < forecast.size();
          if (column.column != nullptr) {
            column.column->setVisible(visible);
          }
          if (!visible) {
            continue;
          }
          column.day->setText(std::get<0>(forecast[i]));
          column.glyph->setGlyph(std::get<1>(forecast[i]));
          column.temps->setText(std::get<2>(forecast[i]));
          column.temps->setVisible(true);
        }
      }
    } else {
      m_lastWeatherFingerprint.clear();
    }
  }
}

lockscreen_login_box::LoginBoxStyle LockSurface::resolveLoginStyle() const {
  if (m_config == nullptr) {
    return lockscreen_login_box::LoginBoxStyle{};
  }
  if (const DesktopWidgetState* loginBox = lockscreen_login_box::findForOutput(
          m_config->config().lockscreenWidgets.widgets, m_connection.outputs(), m_outputKey
      );
      loginBox != nullptr) {
    return lockscreen_login_box::resolveStyle(loginBox->settings);
  }
  return lockscreen_login_box::LoginBoxStyle{};
}

bool LockSurface::isLoginBoxEnabled() const {
  if (m_config == nullptr) {
    return true;
  }
  if (const DesktopWidgetState* loginBox = lockscreen_login_box::findForOutput(
          m_config->config().lockscreenWidgets.widgets, m_connection.outputs(), m_outputKey
      );
      loginBox != nullptr) {
    return loginBox->enabled;
  }
  return true;
}

std::string LockSurface::resolveStatusText(const lockscreen_login_box::LoginBoxStyle& style, bool& isError) const {
  isError = false;
  // Errors always show. Caps Lock has its own toggle. Everything else (idle hint,
  // authenticating, PAM prompts) is gated by showUnlockHint.
  if (m_error) {
    isError = true;
    return m_status;
  }
  if (m_capsLock && style.showCapsLock) {
    isError = true;
    return i18n::tr("lockscreen.caps-lock-on");
  }
  if (!style.showUnlockHint) {
    return {};
  }
  if (m_authenticating || !m_status.empty()) {
    return m_status;
  }
  return i18n::tr("lockscreen.ready");
}

void LockSurface::applyWallpaperTexture() {
  if (usesDesktopCaptureBackground()) {
    applyBlurredDesktopTexture();
    if (m_blurredDesktopTexture.id != 0) {
      return;
    }
  }

  if (!m_wallpaperDirty) {
    return;
  }

  bool loaded = true;
  Color color = rgba(0.0F, 0.0F, 0.0F, 1.0F);
  if (parseColorWallpaperPath(m_wallpaperPath, color)) {
    m_wallpaperLease.reset();
    m_pendingWallpaperLease.reset();
    m_shownWallpaperPath.clear();
    m_pendingWallpaperPath.clear();
    if (m_blurredWallpaperTexture.id != 0 && renderContext() != nullptr) {
      renderContext()->backend().makeCurrentNoSurface();
      renderContext()->textureManager().unload(m_blurredWallpaperTexture);
      m_blurredWallpaperTexture = {};
    }
    m_wallpaper->setSources(
        WallpaperSourceKind::Color, {}, color, WallpaperSourceKind::Image, {}, rgba(0.0F, 0.0F, 0.0F, 1.0F), 0.0F, 0.0F,
        0.0F, 0.0F
    );
    m_wallpaper->setTransition(WallpaperTransition::Fade, 0.0F, TransitionParams{});
    m_wallpaper->setFillMode(m_wallpaperFillMode);
    m_wallpaper->setFillColor(m_wallpaperFillColor);
  } else if (m_textureCache != nullptr && !m_wallpaperPath.empty()) {
    m_wallpaperLease.setCoverage(m_wallpaperCoverage);
    m_pendingWallpaperLease.setCoverage(m_wallpaperCoverage);
    if (m_shownWallpaperPath == m_wallpaperPath) {
      m_pendingWallpaperLease.reset();
      m_pendingWallpaperPath.clear();
    } else if (m_pendingWallpaperPath != m_wallpaperPath && renderContext() != nullptr) {
      m_pendingWallpaperLease = m_textureCache->acquire(
          SharedTextureRequest{.path = m_wallpaperPath, .coverage = m_wallpaperCoverage}, &renderContext()->backend(),
          [this] {
            m_wallpaperDirty = true;
            requestLayout();
          }
      );
      m_pendingWallpaperPath = m_pendingWallpaperLease.empty() ? std::string{} : m_wallpaperPath;
    }

    if (!m_pendingWallpaperLease.empty()) {
      if (m_pendingWallpaperLease.failed()) {
        kLog.warn("failed to load lockscreen wallpaper {}", m_pendingWallpaperPath);
        m_pendingWallpaperLease.reset();
      } else if (m_pendingWallpaperLease.texture().id != 0) {
        m_wallpaperLease = std::move(m_pendingWallpaperLease);
        m_shownWallpaperPath = std::move(m_pendingWallpaperPath);
        m_pendingWallpaperPath.clear();
      }
    }

    const TextureHandle wallpaperTexture = m_wallpaperLease.texture();
    if (wallpaperTexture.id == 0) {
      loaded = false;
    } else {
      loaded = m_pendingWallpaperLease.empty();

      if (m_blurredWallpaperTexture.id != 0 && renderContext() != nullptr) {
        renderContext()->backend().makeCurrentNoSurface();
        renderContext()->textureManager().unload(m_blurredWallpaperTexture);
        m_blurredWallpaperTexture = {};
      }
      if (m_blurIntensity > 0.0F && renderContext() != nullptr) {
        auto* renderer = renderContext();
        renderer->makeCurrent(renderTarget());
        static constexpr int kBlurRounds = 3;
        const float blurRadius = m_blurIntensity * 40.0F;
        const std::uint32_t blurWidth = renderTarget().bufferWidth();
        const std::uint32_t blurHeight = renderTarget().bufferHeight();
        m_blurredWallpaperTexture = m_wallpaperBlurCache.get(
            renderer->backend(), wallpaperTexture, blurWidth, blurHeight, blurRadius, kBlurRounds
        );
      }
      const TextureHandle textureToDisplay =
          m_blurredWallpaperTexture.id != 0 ? m_blurredWallpaperTexture : wallpaperTexture;
      m_wallpaper->setTextures(
          textureToDisplay.id, {}, static_cast<float>(textureToDisplay.width),
          static_cast<float>(textureToDisplay.height), 0.0F, 0.0F
      );
      m_wallpaper->setTransition(WallpaperTransition::Fade, 0.0F, TransitionParams{});
      m_wallpaper->setFillMode(m_wallpaperFillMode);
      m_wallpaper->setFillColor(m_wallpaperFillColor);
    }
  } else if (m_wallpaperPath.empty()) {
    m_wallpaperLease.reset();
    m_pendingWallpaperLease.reset();
    m_shownWallpaperPath.clear();
    m_pendingWallpaperPath.clear();
    m_wallpaper->setTextures({}, {}, 0.0F, 0.0F, 0.0F, 0.0F);
  } else {
    loaded = false;
  }

  m_wallpaperDirty = !loaded;
}

void LockSurface::releaseCaptureTextures() {
  if (renderContext() == nullptr) {
    m_blurredWallpaperTexture = {};
    m_blurredDesktopTexture = {};
    m_transitionCaptureTexture = {};
    m_blurCache.destroy();
    m_wallpaperBlurCache.destroy();
    return;
  }

  auto& tm = renderContext()->textureManager();
  renderContext()->backend().makeCurrentNoSurface();
  if (m_blurredWallpaperTexture.id != 0) {
    tm.unload(m_blurredWallpaperTexture);
    m_blurredWallpaperTexture = {};
  }
  if (m_blurredDesktopTexture.id != 0) {
    tm.unload(m_blurredDesktopTexture);
    m_blurredDesktopTexture = {};
  }
  if (m_transitionCaptureTexture.id != 0) {
    tm.unload(m_transitionCaptureTexture);
    m_transitionCaptureTexture = {};
  }
  m_blurCache.destroy();
  m_wallpaperBlurCache.destroy();
}

void LockSurface::applyBlurredDesktopTexture() {
  if (!m_captureDirty || !usesDesktopCaptureBackground()) {
    return;
  }

  auto* renderer = renderContext();
  if (renderer == nullptr) {
    return;
  }

  const ScreencopyImage& capture = *m_desktopCapture;
  const int texW = capture.width;
  const int texH = capture.height;
  if (texW <= 0 || texH <= 0) {
    return;
  }

  renderer->makeCurrent(renderTarget());
  auto& tm = renderer->textureManager();
  if (m_blurredDesktopTexture.id != 0) {
    tm.unload(m_blurredDesktopTexture);
    m_blurredDesktopTexture = {};
  }

  TextureHandle source = tm.loadFromRgba(capture.rgba.data(), texW, texH, false);
  if (source.id == 0) {
    return;
  }

  static constexpr int kBlurRounds = 3;
  const float blurRadius = m_blurIntensity * 40.0F;
  const std::uint32_t blurWidth = renderTarget().bufferWidth();
  const std::uint32_t blurHeight = renderTarget().bufferHeight();
  // Only reached for a new capture; GL reuses freed texture names, so the id-keyed cache must not skip the rebuild.
  m_blurCache.invalidate();
  m_blurredDesktopTexture =
      m_blurCache.get(renderer->backend(), source, blurWidth, blurHeight, blurRadius, kBlurRounds);
  // The blurred copy is all that is drawn; drop the full-resolution source.
  tm.unload(source);
  if (m_blurredDesktopTexture.id == 0) {
    return;
  }

  m_wallpaper->setTextures(
      m_blurredDesktopTexture.id, {}, static_cast<float>(m_blurredDesktopTexture.width),
      static_cast<float>(m_blurredDesktopTexture.height), 0.0F, 0.0F
  );
  m_wallpaper->setTransition(WallpaperTransition::Fade, 0.0F, TransitionParams{});
  m_wallpaper->setFillMode(m_wallpaperFillMode);
  m_wallpaper->setFillColor(rgba(0.0F, 0.0F, 0.0F, 0.0F));
  m_backdrop->setVisible(false);
  m_captureDirty = false;
  m_wallpaperDirty = false;
}

void LockSurface::onGpuResourcesInvalidated() {
  invalidateSleepFrame();
  const bool exitWasActive =
      m_transitionPhase == TransitionPhase::Exiting || m_transitionPhase == TransitionPhase::ExitEndpoint;
  const bool entryWasActive = m_transitionPhase == TransitionPhase::Cover
      || m_transitionPhase == TransitionPhase::FinalPrime
      || m_transitionPhase == TransitionPhase::Ready
      || m_transitionPhase == TransitionPhase::Entering
      || m_transitionPhase == TransitionPhase::EnterEndpoint;
  cancelTransitionAnimation();
  releaseCaptureTextures();

  if (exitWasActive) {
    m_transitionPhase = TransitionPhase::ExitComplete;
    m_transitionProgress = 0.0F;
    notifyTransitionStateChanged();
  } else if (entryWasActive) {
    m_transitionPhase = TransitionPhase::Stable;
    m_transitionProgress = 1.0F;
  }

  m_captureDirty = true;
  m_wallpaperDirty = true;
  requestLayout();
}

void LockSurface::prepareForGraphicsReset() noexcept {
  m_blurCache.abandon();
  m_wallpaperBlurCache.abandon();
  m_blurredWallpaperTexture = {};
  m_blurredDesktopTexture = {};
  m_transitionCaptureTexture = {};
  m_captureDirty = true;
  m_wallpaperDirty = true;
}

void LockSurface::forceRepaintAfterResume() {
  invalidateSleepFrame();
  discardPendingFrameCallback();
  const bool exiting =
      m_transitionPhase == TransitionPhase::Exiting || m_transitionPhase == TransitionPhase::ExitEndpoint;
  cancelTransitionAnimation();
  if (exiting) {
    m_transitionPhase = TransitionPhase::ExitComplete;
    m_transitionProgress = 0.0F;
    notifyTransitionStateChanged();
  } else if (m_transitionPhase != TransitionPhase::Disabled && m_transitionPhase != TransitionPhase::ExitComplete) {
    m_transitionPhase = TransitionPhase::Stable;
    m_transitionProgress = 1.0F;
  }
  syncTransitionCover();
  requestUpdate();
  requestRedraw();
}

void LockSurface::invalidateSleepFrame() {
  m_sleepFrameReady = false;
  if (m_sleepFrameCallback != nullptr) {
    wl_callback_destroy(m_sleepFrameCallback);
    m_sleepFrameCallback = nullptr;
  }
}

void LockSurface::render() {
  if (m_surface != nullptr
      && renderContext() != nullptr
      && renderTarget().isReady()
      && m_locked
      && !m_sleepFrameReady
      && m_sleepFrameCallback == nullptr
      && (m_transitionPhase == TransitionPhase::Disabled
          || m_transitionPhase == TransitionPhase::EnterEndpoint
          || m_transitionPhase == TransitionPhase::Stable)) {
    // This callback belongs to the uncovered buffer committed by this render, not an earlier animation frame.
    static const wl_callback_listener listener = {.done = &LockSurface::handleSleepFrameDone};
    m_sleepFrameCallback = wl_surface_frame(m_surface);
    if (m_sleepFrameCallback != nullptr) {
      wl_callback_add_listener(m_sleepFrameCallback, &listener, this);
    }
  }
  Surface::render();
}

void LockSurface::handleSleepFrameDone(void* data, wl_callback* callback, std::uint32_t /*callbackData*/) {
  auto* self = static_cast<LockSurface*>(data);
  if (callback != self->m_sleepFrameCallback) {
    return;
  }
  wl_callback_destroy(callback);
  self->m_sleepFrameCallback = nullptr;
  if (!self->m_locked
      || (self->m_transitionPhase != TransitionPhase::Disabled
          && self->m_transitionPhase != TransitionPhase::EnterEndpoint
          && self->m_transitionPhase != TransitionPhase::Stable)) {
    return;
  }
  self->markSleepFrameShown();
}

void LockSurface::markSleepFrameShown() {
  m_sleepFrameReady = true;
  if (m_transitionPhase == TransitionPhase::EnterEndpoint) {
    m_transitionPhase = TransitionPhase::Stable;
    notifyTransitionStateChanged();
  }
  kLog.debug("lock surface ready for sleep output={}", m_outputKey);
  if (m_sleepReadyCallback) {
    m_sleepReadyCallback();
  }
}

void LockSurface::onFrameCallbackDone() {
  if (m_transitionPhase == TransitionPhase::Cover) {
    m_transitionPhase = TransitionPhase::FinalPrime;
    requestUpdate();
    return;
  }
  if (m_transitionPhase == TransitionPhase::FinalPrime) {
    m_transitionPhase = TransitionPhase::Ready;
    if (m_enterTransitionRequested) {
      beginEnterAnimation();
    }
    notifyTransitionStateChanged();
    return;
  }
  if (m_transitionPhase == TransitionPhase::ExitEndpoint) {
    m_transitionPhase = TransitionPhase::ExitComplete;
    notifyTransitionStateChanged();
  }
}
