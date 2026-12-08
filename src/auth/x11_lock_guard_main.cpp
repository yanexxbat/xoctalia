// noctalia-x11-lock-guard: keeps an X11 session locked when the shell dies while it is locked.
//
// X11 has nothing like ext-session-lock-v1, where the compositor keeps the session locked if the locker crashes. The
// shell starts this guard (detached, own session) for every lock and talks to it over its stdin:
//   'L'  the shell has locked the session
//   'U'  the shell unlocked it: exit
// End of file before 'U' means the shell exited or crashed with the session locked (or locking). The guard then covers
// the screen with a black window, grabs the keyboard and pointer (retrying until it gets them), and unlocks only after
// the user's password passes noctalia-pam-helper. It deliberately has no dependencies beyond Xlib, XCB RandR and
// xkbcommon, and no configuration: its job is to be small and still work when the shell does not.

#include "auth/pam_helper_protocol.h"

namespace {
  // Read before Xlib, which defines Status and Success as macros.
  constexpr auto kPamSuccess = static_cast<std::uint8_t>(pam_helper::Status::Success);
  constexpr auto kPamFailed = static_cast<std::uint8_t>(pam_helper::Status::Failed);
} // namespace

#include <X11/Xlib-xcb.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <xcb/randr.h>
#include <xkbcommon/xkbcommon.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#ifndef NOCTALIA_PAM_HELPER
#define NOCTALIA_PAM_HELPER ""
#endif

namespace {

  struct Rect {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
  };

  enum class Prompt : std::uint8_t { Idle, Checking, Failed, Error };

  struct Guard {
    Display* display = nullptr;
    int screen = 0;
    Window root = 0;
    Window window = 0;
    GC gc = nullptr;
    XFontStruct* font = nullptr;
    std::vector<Rect> monitors;
    std::string password;
    Prompt prompt = Prompt::Idle;
    bool grabbed = false;
  };

  void secureClear(std::string& value) {
    if (!value.empty()) {
      volatile char* bytes = value.data();
      for (std::size_t i = 0; i < value.size(); ++i) {
        bytes[i] = 0;
      }
    }
    value.clear();
  }

  std::string selfDir() {
    std::array<char, PATH_MAX> exe{};
    const ssize_t n = ::readlink("/proc/self/exe", exe.data(), exe.size() - 1);
    if (n <= 0) {
      return {};
    }
    std::string path(exe.data(), static_cast<std::size_t>(n));
    const auto slash = path.rfind('/');
    return slash == std::string::npos ? std::string() : path.substr(0, slash + 1);
  }

  std::string resolveHelper() {
    if (const char* env = std::getenv("NOCTALIA_PAM_HELPER_PATH"); env != nullptr && *env == '/') {
      return env;
    }
    if (std::string beside = selfDir() + "noctalia-pam-helper"; ::access(beside.c_str(), X_OK) == 0) {
      return beside;
    }
    return NOCTALIA_PAM_HELPER;
  }

  // Runs noctalia-pam-helper for the current user. Returns 0 on success, 1 on a wrong password, 2 on any other error.
  int authenticate(const std::string& password) {
    const std::string helper = resolveHelper();
    if (helper.empty() || password.size() > pam_helper::kMaxPasswordBytes) {
      return 2;
    }
    int toHelper[2];
    int fromHelper[2];
    if (::pipe2(toHelper, O_CLOEXEC) != 0) {
      return 2;
    }
    if (::pipe2(fromHelper, O_CLOEXEC) != 0) {
      ::close(toHelper[0]);
      ::close(toHelper[1]);
      return 2;
    }
    const pid_t pid = ::fork();
    if (pid < 0) {
      for (int fd : {toHelper[0], toHelper[1], fromHelper[0], fromHelper[1]}) {
        ::close(fd);
      }
      return 2;
    }
    if (pid == 0) {
      ::dup2(toHelper[0], STDIN_FILENO);
      ::dup2(fromHelper[1], STDOUT_FILENO);
      char* const argv[] = {const_cast<char*>(helper.c_str()), nullptr};
      ::execv(helper.c_str(), argv);
      ::_exit(127);
    }
    ::close(toHelper[0]);
    ::close(fromHelper[1]);
    const auto length = static_cast<std::uint32_t>(password.size());
    const bool sent = pam_helper::writeAll(toHelper[1], &pam_helper::kProtocolVersion, 1)
        && pam_helper::writeAll(toHelper[1], &length, sizeof(length))
        && (length == 0 || pam_helper::writeAll(toHelper[1], password.data(), length));
    ::close(toHelper[1]);
    std::uint8_t version = 0;
    std::uint8_t status = 0;
    std::int32_t rc = 0;
    const bool replied = sent
        && pam_helper::readAll(fromHelper[0], &version, 1)
        && pam_helper::readAll(fromHelper[0], &status, 1)
        && pam_helper::readAll(fromHelper[0], &rc, sizeof(rc));
    ::close(fromHelper[0]);
    int exitStatus = 0;
    while (::waitpid(pid, &exitStatus, 0) < 0 && errno == EINTR) {
    }
    if (!replied || version != pam_helper::kProtocolVersion) {
      return 2;
    }
    if (status == kPamSuccess) {
      return 0;
    }
    return status == kPamFailed ? 1 : 2;
  }

  void loadMonitors(Guard& guard) {
    guard.monitors.clear();
    xcb_connection_t* xcb = XGetXCBConnection(guard.display);
    auto* reply = xcb_randr_get_monitors_reply(xcb, xcb_randr_get_monitors(xcb, static_cast<xcb_window_t>(guard.root), 1), nullptr);
    if (reply != nullptr) {
      for (auto it = xcb_randr_get_monitors_monitors_iterator(reply); it.rem > 0; xcb_randr_monitor_info_next(&it)) {
        guard.monitors.push_back({it.data->x, it.data->y, it.data->width, it.data->height});
      }
      std::free(reply);
    }
    if (guard.monitors.empty()) {
      guard.monitors.push_back(
          {0, 0, DisplayWidth(guard.display, guard.screen), DisplayHeight(guard.display, guard.screen)}
      );
    }
  }

  unsigned long color(Guard& guard, const char* spec, unsigned long fallback) {
    XColor exact{};
    XColor screenColor{};
    if (XAllocNamedColor(
            guard.display, DefaultColormap(guard.display, guard.screen), spec, &screenColor, &exact
        )
        != 0) {
      return screenColor.pixel;
    }
    return fallback;
  }

  void drawCentered(Guard& guard, const Rect& monitor, int y, const std::string& text) {
    const int width = guard.font != nullptr ? XTextWidth(guard.font, text.data(), static_cast<int>(text.size()))
                                            : static_cast<int>(text.size()) * 8;
    XDrawString(
        guard.display, guard.window, guard.gc, monitor.x + (monitor.width - width) / 2, y, text.data(),
        static_cast<int>(text.size())
    );
  }

  void redraw(Guard& guard) {
    const unsigned long black = BlackPixel(guard.display, guard.screen);
    const unsigned long white = WhitePixel(guard.display, guard.screen);
    XSetForeground(guard.display, guard.gc, black);
    XFillRectangle(
        guard.display, guard.window, guard.gc, 0, 0, static_cast<unsigned>(DisplayWidth(guard.display, guard.screen)),
        static_cast<unsigned>(DisplayHeight(guard.display, guard.screen))
    );
    const int lineHeight = guard.font != nullptr ? guard.font->ascent + guard.font->descent + 8 : 24;
    for (const Rect& monitor : guard.monitors) {
      const int centerY = monitor.y + monitor.height / 2;
      XSetForeground(guard.display, guard.gc, color(guard, "#c0c0c0", white));
      drawCentered(guard, monitor, centerY - 2 * lineHeight, "This session is locked.");
      drawCentered(guard, monitor, centerY - lineHeight, "Type your password and press Enter.");

      // One box per typed character, never the characters themselves.
      const int box = 10;
      const int gap = 6;
      const int count = static_cast<int>(std::min<std::size_t>(guard.password.size(), 32));
      const int total = count * box + std::max(0, count - 1) * gap;
      int x = monitor.x + (monitor.width - total) / 2;
      XSetForeground(guard.display, guard.gc, white);
      for (int i = 0; i < count; ++i) {
        XFillRectangle(guard.display, guard.window, guard.gc, x, centerY, box, box);
        x += box + gap;
      }

      const char* status = nullptr;
      switch (guard.prompt) {
      case Prompt::Idle:
        break;
      case Prompt::Checking:
        status = "Checking...";
        break;
      case Prompt::Failed:
        status = "Wrong password.";
        break;
      case Prompt::Error:
        status = "Authentication is unavailable (noctalia-pam-helper failed).";
        break;
      }
      if (status != nullptr) {
        XSetForeground(
            guard.display, guard.gc, guard.prompt == Prompt::Checking ? white : color(guard, "#ff6060", white)
        );
        drawCentered(guard, monitor, centerY + 2 * lineHeight, status);
      }
      if (!guard.grabbed) {
        XSetForeground(guard.display, guard.gc, color(guard, "#ffb040", white));
        drawCentered(guard, monitor, centerY + 3 * lineHeight, "Waiting for the keyboard...");
      }
    }
    XFlush(guard.display);
  }

  bool grab(Guard& guard) {
    if (XGrabKeyboard(guard.display, guard.window, False, GrabModeAsync, GrabModeAsync, CurrentTime) != GrabSuccess) {
      return false;
    }
    constexpr unsigned kMask = ButtonPressMask | ButtonReleaseMask | PointerMotionMask;
    if (XGrabPointer(
            guard.display, guard.window, False, kMask, GrabModeAsync, GrabModeAsync, None, None, CurrentTime
        )
        != GrabSuccess) {
      XUngrabKeyboard(guard.display, CurrentTime);
      return false;
    }
    return true;
  }

  void cover(Guard& guard) {
    XMapRaised(guard.display, guard.window);
    XSelectInput(guard.display, guard.root, SubstructureNotifyMask | StructureNotifyMask);
    loadMonitors(guard);
    XFlush(guard.display);
  }

  // Returns true when the user authenticated.
  bool handleKey(Guard& guard, XKeyEvent& event) {
    std::array<char, 32> latin{};
    KeySym keysym = NoSymbol;
    XLookupString(&event, latin.data(), static_cast<int>(latin.size()), &keysym, nullptr);
    switch (keysym) {
    case XK_Return:
    case XK_KP_Enter: {
      if (guard.password.empty()) {
        return false;
      }
      guard.prompt = Prompt::Checking;
      redraw(guard);
      const int result = authenticate(guard.password);
      secureClear(guard.password);
      if (result == 0) {
        return true;
      }
      guard.prompt = result == 1 ? Prompt::Failed : Prompt::Error;
      // Keys typed while PAM was busy were never meant for the next attempt.
      XSync(guard.display, False);
      XEvent stale;
      while (XCheckTypedEvent(guard.display, KeyPress, &stale)) {
      }
      return false;
    }
    case XK_Escape:
      secureClear(guard.password);
      guard.prompt = Prompt::Idle;
      return false;
    case XK_BackSpace:
      // Drop one UTF-8 character.
      while (!guard.password.empty()) {
        const auto last = static_cast<unsigned char>(guard.password.back());
        guard.password.pop_back();
        if ((last & 0xC0) != 0x80) {
          break;
        }
      }
      return false;
    default:
      break;
    }
    if ((event.state & ControlMask) != 0) {
      if (keysym == XK_u || keysym == XK_U) {
        secureClear(guard.password);
      }
      return false;
    }
    std::array<char, 16> utf8{};
    const int length = xkb_keysym_to_utf8(static_cast<xkb_keysym_t>(keysym), utf8.data(), utf8.size());
    // xkb_keysym_to_utf8 counts the terminating NUL; control characters are not password input.
    if (length > 1 && static_cast<unsigned char>(utf8[0]) >= 0x20 && utf8[0] != 0x7F) {
      if (guard.password.size() < pam_helper::kMaxPasswordBytes - 8) {
        guard.password.append(utf8.data(), static_cast<std::size_t>(length - 1));
        guard.prompt = Prompt::Idle;
      }
    }
    return false;
  }

  int runLock(Guard& guard) {
    cover(guard);
    redraw(guard);
    const int xfd = ConnectionNumber(guard.display);
    bool raiseQueued = false;
    for (;;) {
      if (!guard.grabbed) {
        guard.grabbed = grab(guard);
        if (guard.grabbed) {
          redraw(guard);
        }
      }
      if (raiseQueued) {
        XRaiseWindow(guard.display, guard.window);
        XFlush(guard.display);
        raiseQueued = false;
      }
      while (XPending(guard.display) > 0) {
        XEvent event;
        XNextEvent(guard.display, &event);
        switch (event.type) {
        case Expose:
          if (event.xexpose.count == 0) {
            redraw(guard);
          }
          break;
        case KeyPress:
          if (handleKey(guard, event.xkey)) {
            XUngrabKeyboard(guard.display, CurrentTime);
            XUngrabPointer(guard.display, CurrentTime);
            XDestroyWindow(guard.display, guard.window);
            XFlush(guard.display);
            return 0;
          }
          redraw(guard);
          break;
        case MapNotify:
          if (event.xmap.window != guard.window) {
            raiseQueued = true;
          }
          break;
        case ConfigureNotify:
          if (event.xconfigure.window == guard.root) {
            // Screen size or monitor layout changed.
            const auto width = static_cast<unsigned>(DisplayWidth(guard.display, guard.screen));
            const auto height = static_cast<unsigned>(DisplayHeight(guard.display, guard.screen));
            XMoveResizeWindow(guard.display, guard.window, 0, 0, std::max(width, 1U), std::max(height, 1U));
            loadMonitors(guard);
            redraw(guard);
          } else if (event.xconfigure.window != guard.window) {
            raiseQueued = true;
          }
          break;
        default:
          break;
        }
      }
      pollfd fd{.fd = xfd, .events = POLLIN, .revents = 0};
      // Poll for the grab while another client holds it; otherwise sleep until an event (and re-raise once a second).
      (void)::poll(&fd, 1, guard.grabbed ? 1000 : 50);
      if ((fd.revents & (POLLERR | POLLHUP)) != 0) {
        return 1; // the X server is gone, and with it the session
      }
      if (fd.revents == 0) {
        raiseQueued = true;
      }
    }
  }

} // namespace

int main() {
  ::signal(SIGPIPE, SIG_IGN);
  ::signal(SIGHUP, SIG_IGN);
  ::signal(SIGINT, SIG_IGN);

  Guard guard;
  guard.display = XOpenDisplay(nullptr);
  if (guard.display == nullptr) {
    std::fprintf(stderr, "noctalia-x11-lock-guard: cannot open the X display\n");
    return 1;
  }
  guard.screen = DefaultScreen(guard.display);
  guard.root = RootWindow(guard.display, guard.screen);

  // Created now, mapped only when needed, so taking over is a single request.
  XSetWindowAttributes attributes{};
  attributes.override_redirect = True;
  attributes.background_pixel = BlackPixel(guard.display, guard.screen);
  attributes.event_mask = ExposureMask | KeyPressMask | ButtonPressMask;
  guard.window = XCreateWindow(
      guard.display, guard.root, 0, 0, static_cast<unsigned>(DisplayWidth(guard.display, guard.screen)),
      static_cast<unsigned>(DisplayHeight(guard.display, guard.screen)), 0, CopyFromParent, InputOutput,
      CopyFromParent, CWOverrideRedirect | CWBackPixel | CWEventMask, &attributes
  );
  XStoreName(guard.display, guard.window, "noctalia-x11-lock-guard");
  XClassHint hint{const_cast<char*>("noctalia-lock-guard"), const_cast<char*>("noctalia")};
  XSetClassHint(guard.display, guard.window, &hint);
  guard.gc = XCreateGC(guard.display, guard.window, 0, nullptr);
  for (const char* name : {"-misc-fixed-bold-r-normal--18-*-*-*-*-*-iso8859-1", "9x15bold", "fixed"}) {
    guard.font = XLoadQueryFont(guard.display, name);
    if (guard.font != nullptr) {
      XSetFont(guard.display, guard.gc, guard.font->fid);
      break;
    }
  }
  XFlush(guard.display);

  // Wait for the shell's verdict on stdin. The X connection is drained too, so the server never blocks on us.
  const int xfd = ConnectionNumber(guard.display);
  for (;;) {
    std::array<pollfd, 2> fds{{{.fd = STDIN_FILENO, .events = POLLIN, .revents = 0},
                               {.fd = xfd, .events = POLLIN, .revents = 0}}};
    if (::poll(fds.data(), fds.size(), -1) < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    if ((fds[1].revents & (POLLERR | POLLHUP)) != 0) {
      return 0; // X server gone: nothing left to protect
    }
    while (XPending(guard.display) > 0) {
      XEvent event;
      XNextEvent(guard.display, &event);
    }
    if (fds[0].revents == 0) {
      continue;
    }
    char message = 0;
    const ssize_t n = ::read(STDIN_FILENO, &message, 1);
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n == 1 && message == 'U') {
      return 0;
    }
    if (n == 1) {
      continue; // 'L' (or anything else): keep watching
    }
    break; // end of file or error: the shell is gone
  }

  std::fprintf(stderr, "noctalia-x11-lock-guard: the shell went away while the session was locked; locking\n");
  return runLock(guard);
}
