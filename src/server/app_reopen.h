#pragma once

#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct sd_bus;
struct sd_bus_slot;
struct wl_event_source;

namespace umbriel {

  class MasterStackLayout;
  class Server;
  class View;
  class Workspace;
  struct ResolvedWindowRule;
  struct WorkspaceLaunchAnchor;

  // general.reopen_apps, and the choice remembered over it (`umbriel reopen-apps on|off`, which the switch in
  // Noctalia's power menu sends). While it is on, Umbriel holds a "delay" lock with logind. When logind announces a
  // shutdown or reboot (PrepareForShutdown), the open windows are noted in $XDG_STATE_HOME/umbriel/reopen.json and the
  // lock is let go; with "always" a session-quit notes them too. Each window is noted with its output and workspace,
  // whether it floats and where, its maximize and fullscreen state, and its place in a master layout. The note is used
  // once: at the next start, after Noctalia's tray is up, each application starts again through its desktop entry, and
  // its windows take their notes in order as they first open. After that they are the user's.
  class AppReopen {
  public:
    explicit AppReopen(Server& server);
    ~AppReopen();

    AppReopen(const AppReopen&) = delete;
    AppReopen& operator=(const AppReopen&) = delete;

    // At startup: reopens what the last session noted.
    void restore();
    // session-quit: with "always", notes the open windows.
    void sessionQuit();
    // Whether the open windows are noted at a shutdown: the remembered choice, else general.reopen_apps.
    bool enabled() const;
    bool remembered() const { return m_choice.has_value(); }
    // Remembers `choice` across restarts, or forgets it (nullopt) so general.reopen_apps decides again. False when the
    // choice cannot be written.
    bool remember(std::optional<bool> choice);
    // After a config reload or a new choice: holds logind's delay lock while the windows are to be noted.
    void refresh();

    // From view/view_lifecycle.cpp, as a window opens. A window of an application being reopened takes the next note
    // of that application, and is put on the workspace the note names.
    void claim(View& view);
    // Lays the claimed note over the opening rules: floating, its box, maximize, fullscreen. False when there is none.
    bool applyNote(const View& view, ResolvedWindowRule& rule) const;
    // The window is placed: a tile in a master layout goes back to its place there. The note is used up.
    void opened(View& view);
    // The window is gone.
    void forget(const View& view);

    // For the sd-bus callbacks in app_reopen.cpp.
    void prepareForShutdown(bool start);
    void shutdownDelayTaken(int fd);
    void shutdownDelayFailed(std::string_view reason);
    void trayReady();

    struct Bus {
      sd_bus* bus = nullptr;
      wl_event_source* source = nullptr;
    };

  private:
    using Clock = std::chrono::steady_clock;

    // One window, as it was when it was noted.
    struct Note {
      std::string appId;
      std::string output;
      std::string workspaceName;
      // From 1; 0 when the window was on no output's workspace.
      std::size_t workspace = 0;
      bool floating = false;
      // A floating window's box: its content's offset into the output's usable area, and its size.
      bool box = false;
      int x = 0;
      int y = 0;
      int width = 0;
      int height = 0;
      bool maximized = false;
      bool maximizedToEdges = false;
      bool fullscreen = false;
      // A tile's place in a master layout: master rows first, then the stack's; -1 for none. masterRows is how many
      // rows the master area had.
      int tile = -1;
      int masterRows = 0;
      // The workspace it goes to, made and held from the launch on, so that workspaces made for the windows that
      // come later keep their order.
      std::shared_ptr<WorkspaceLaunchAnchor> anchor;
    };

    // The notes an application's windows have yet to take, in order.
    struct Pending {
      std::string appId;
      std::vector<Note> notes;
      Clock::time_point deadline;
    };

    // A window between its opening and its first map, and the note it took.
    struct Claim {
      const View* view = nullptr;
      Note note;
    };

    // A reopened tile and its noted place, for the tiles reopened after it.
    struct Tile {
      const View* view = nullptr;
      int tile = -1;
      bool master = false;
    };

    void save(std::string_view reason);
    void takeShutdownDelay();
    void releaseShutdownDelay();
    void waitForTray();
    void scheduleLaunch();
    void launch();
    void closeUserBus();
    void expire();
    void armExpiry();
    Workspace* destination(const Note& note) const;
    const Claim* claimOf(const View& view) const;
    const Tile* tileOf(const View* view) const;
    void placeTile(View& view, MasterStackLayout& layout, const Note& note);
    static int onTrayTimeout(void* data);
    static void onLaunchIdle(void* data);
    static int onExpiryTimer(void* data);

    Server& m_server;
    Bus m_system;
    Bus m_user;
    sd_bus_slot* m_shutdownSlot = nullptr;
    sd_bus_slot* m_traySlot = nullptr;
    wl_event_source* m_trayTimer = nullptr;
    wl_event_source* m_launchIdle = nullptr;
    wl_event_source* m_expiryTimer = nullptr;
    std::vector<Note> m_notes;
    std::vector<Pending> m_pending;
    std::vector<Claim> m_claims;
    std::vector<Tile> m_tiles;
    std::optional<bool> m_choice;
    std::size_t m_placements = 0;
    int m_delayFd = -1;
    bool m_delayPending = false;
    bool m_shuttingDown = false;
  };

} // namespace umbriel
