#include "server/app_reopen.h"

#include "config/config.h"
#include "core/log.h"
#include "core/private_state_file.h"
#include "core/process.h"
#include "layout/master.h"
#include "output/output.h"
#include "server/ipc_commands.h"
#include "server/server.h"
#include "view/view.h"
#include "wlr.h"
#include "workspace/workspace.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <unistd.h>
#include <wayland-server-core.h>

#if UMBRIEL_HAS_SD_BUS
#include <poll.h>
#include <systemd/sd-bus.h>
#endif

namespace umbriel {

  namespace {
    constexpr Logger kLog("reopen");

    constexpr std::size_t kMaxWindows = 64;
    constexpr int kMaxWorkspacePosition = 64;
    constexpr int kMaxExtent = 65536;
    constexpr std::size_t kMaxStateBytes = 256 * 1024;
    constexpr std::size_t kMaxChoiceBytes = 64;
    // Tray applications register their icon with the shell's status-notifier watcher as they start; started before
    // it, they have none. The reopen waits this long for it, then goes ahead regardless.
    constexpr int kTrayWaitMs = 10000;
    // How long a started application has for its first window to take a note, and then each next window after the
    // one before. Windows that come later, or that the user opens, open as usual.
    constexpr int kFirstWindowWaitMs = 90000;
    constexpr int kNextWindowWaitMs = 10000;
    // How long a claimed workspace waits for its window to map, as an activation token's would.
    constexpr uint32_t kPlacementTimeoutMs = 30000;

    // A file in $XDG_STATE_HOME/umbriel, else ~/.local/state/umbriel; empty when neither can be known.
    std::filesystem::path stateFile(std::string_view name) {
      if (const char* state = std::getenv("XDG_STATE_HOME"); state != nullptr && state[0] == '/') {
        return std::filesystem::path(state) / "umbriel" / name;
      }
      if (const char* home = std::getenv("HOME"); home != nullptr && home[0] == '/') {
        return std::filesystem::path(home) / ".local/state/umbriel" / name;
      }
      return {};
    }

    int intField(const nlohmann::json& item, const char* key, int fallback, int low, int high) {
      const auto found = item.find(key);
      if (found == item.end() || !found->is_number_integer()) {
        return fallback;
      }
      return static_cast<int>(std::clamp<std::int64_t>(found->get<std::int64_t>(), low, high));
    }

    bool boolField(const nlohmann::json& item, const char* key) {
      const auto found = item.find(key);
      return found != item.end() && found->is_boolean() && found->get<bool>();
    }

    std::string stringField(const nlohmann::json& item, const char* key) {
      const auto found = item.find(key);
      return found != item.end() && found->is_string() ? found->get<std::string>() : std::string();
    }

    std::string lowercase(std::string_view text) {
      std::string out(text);
      std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
      return out;
    }

    std::string trimmed(std::string_view text) {
      const std::size_t first = text.find_first_not_of(" \t\r\n");
      if (first == std::string_view::npos) {
        return {};
      }
      const std::size_t last = text.find_last_not_of(" \t\r\n");
      return std::string(text.substr(first, last - first + 1));
    }

    // A desktop entry string's general escapes: \s \n \t \r \\. Others stay, for the Exec quoting rules.
    std::string unescaped(std::string_view value) {
      std::string out;
      out.reserve(value.size());
      for (std::size_t index = 0; index < value.size(); ++index) {
        if (value[index] != '\\' || index + 1 == value.size()) {
          out += value[index];
          continue;
        }
        const char next = value[++index];
        switch (next) {
        case 's':
          out += ' ';
          break;
        case 'n':
          out += '\n';
          break;
        case 't':
          out += '\t';
          break;
        case 'r':
          out += '\r';
          break;
        case '\\':
          out += '\\';
          break;
        default:
          out += '\\';
          out += next;
          break;
        }
      }
      return out;
    }

    struct DesktopEntry {
      std::filesystem::path file;
      std::string type;
      std::string name;
      std::string icon;
      std::string exec;
      std::string tryExec;
      std::string path;
      std::string startupWmClass;
      bool noDisplay = false;
      bool hidden = false;
      bool terminal = false;
    };

    // The keys of the [Desktop Entry] group this needs; localized ones are left out.
    std::optional<DesktopEntry> readDesktopEntry(const std::filesystem::path& file) {
      std::ifstream in(file);
      if (!in) {
        return std::nullopt;
      }
      DesktopEntry entry;
      entry.file = file;
      bool mainGroup = false;
      for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') {
          line.pop_back();
        }
        if (line.empty() || line.front() == '#') {
          continue;
        }
        if (line.front() == '[') {
          mainGroup = line == "[Desktop Entry]";
          continue;
        }
        const std::size_t equals = line.find('=');
        if (!mainGroup || equals == std::string::npos) {
          continue;
        }
        const std::string key = trimmed(std::string_view(line).substr(0, equals));
        const std::string value = unescaped(trimmed(std::string_view(line).substr(equals + 1)));
        if (key == "Type") {
          entry.type = value;
        } else if (key == "Name") {
          entry.name = value;
        } else if (key == "Icon") {
          entry.icon = value;
        } else if (key == "Exec") {
          entry.exec = value;
        } else if (key == "TryExec") {
          entry.tryExec = value;
        } else if (key == "Path") {
          entry.path = value;
        } else if (key == "StartupWMClass") {
          entry.startupWmClass = value;
        } else if (key == "NoDisplay") {
          entry.noDisplay = value == "true";
        } else if (key == "Hidden") {
          entry.hidden = value == "true";
        } else if (key == "Terminal") {
          entry.terminal = value == "true";
        }
      }
      return entry;
    }

    // $XDG_DATA_HOME/applications, then those of $XDG_DATA_DIRS, in the order lookups take them.
    std::vector<std::filesystem::path> applicationDirectories() {
      std::vector<std::filesystem::path> directories;
      const char* dataHome = std::getenv("XDG_DATA_HOME");
      const char* home = std::getenv("HOME");
      if (dataHome != nullptr && dataHome[0] == '/') {
        directories.push_back(std::filesystem::path(dataHome) / "applications");
      } else if (home != nullptr && home[0] == '/') {
        directories.push_back(std::filesystem::path(home) / ".local/share/applications");
      }
      const char* dataDirs = std::getenv("XDG_DATA_DIRS");
      const std::string_view list =
          dataDirs != nullptr && dataDirs[0] != '\0' ? std::string_view(dataDirs) : "/usr/local/share:/usr/share";
      std::size_t start = 0;
      while (start <= list.size()) {
        const std::size_t end = std::min(list.find(':', start), list.size());
        const std::string_view directory = list.substr(start, end - start);
        if (!directory.empty() && directory.front() == '/') {
          directories.push_back(std::filesystem::path(directory) / "applications");
        }
        start = end + 1;
      }
      return directories;
    }

    // An application ID's desktop entry: <id>.desktop or its lower-case form, else an entry whose StartupWMClass is
    // the ID, which is how X11 applications such as JetBrains IDEs name their windows.
    std::optional<DesktopEntry> desktopEntryFor(std::string_view appId) {
      const std::vector<std::filesystem::path> directories = applicationDirectories();
      const std::string lower = lowercase(appId);
      const std::array<std::string, 2> names{std::string(appId) + ".desktop", lower + ".desktop"};
      for (const std::filesystem::path& directory : directories) {
        for (const std::string& name : names) {
          const std::filesystem::path file = directory / name;
          std::error_code error;
          if (std::filesystem::is_regular_file(file, error)) {
            if (std::optional<DesktopEntry> entry = readDesktopEntry(file)) {
              return entry;
            }
          }
        }
      }
      for (const std::filesystem::path& directory : directories) {
        std::error_code error;
        for (std::filesystem::directory_iterator it(directory, error);
             !error && it != std::filesystem::directory_iterator(); it.increment(error)) {
          const std::filesystem::path& file = it->path();
          std::error_code fileError;
          if (file.extension() != ".desktop" || !std::filesystem::is_regular_file(file, fileError)) {
            continue;
          }
          std::optional<DesktopEntry> entry = readDesktopEntry(file);
          if (entry && !entry->startupWmClass.empty() && lowercase(entry->startupWmClass) == lower) {
            return entry;
          }
        }
      }
      return std::nullopt;
    }

    bool installed(const DesktopEntry& entry) {
      return entry.tryExec.empty() || !resolveExecutable(entry.tryExec.c_str()).empty();
    }

    std::string shellQuote(std::string_view value) {
      std::string quoted = "'";
      for (const char character : value) {
        if (character == '\'') {
          quoted += "'\\''";
        } else {
          quoted += character;
        }
      }
      quoted += '\'';
      return quoted;
    }

    // An unquoted Exec argument with its field codes expanded. A lone file or URL code (or a deprecated one) leaves
    // no argument behind, as no files or URLs are passed; %i becomes --icon and the entry's icon.
    void expandFieldCodes(const std::string& argument, const DesktopEntry& entry, std::vector<std::string>& out) {
      static constexpr std::array<std::string_view, 10> kDropped{"%f", "%F", "%u", "%U", "%d",
                                                                 "%D", "%n", "%N", "%v", "%m"};
      if (std::ranges::any_of(kDropped, [&argument](std::string_view code) { return argument == code; })) {
        return;
      }
      if (argument == "%i") {
        if (!entry.icon.empty()) {
          out.emplace_back("--icon");
          out.push_back(entry.icon);
        }
        return;
      }
      std::string expanded;
      for (std::size_t index = 0; index < argument.size(); ++index) {
        if (argument[index] != '%' || index + 1 == argument.size()) {
          expanded += argument[index];
          continue;
        }
        switch (argument[++index]) {
        case '%':
          expanded += '%';
          break;
        case 'c':
          expanded += entry.name;
          break;
        case 'k':
          expanded += entry.file.string();
          break;
        default:
          break;
        }
      }
      out.push_back(std::move(expanded));
    }

    // The shell command that starts `entry` with no files or URLs, by the desktop entry specification's Exec rules:
    // arguments split at blanks outside double quotes, with \" \` \$ \\ escaped inside them. Empty when Exec is
    // missing or malformed.
    std::string launchCommand(const DesktopEntry& entry) {
      std::vector<std::string> arguments;
      std::string current;
      bool inArgument = false;
      bool inQuotes = false;
      bool quoted = false;
      const auto finish = [&] {
        if (!inArgument) {
          return;
        }
        if (quoted) {
          arguments.push_back(current);
        } else {
          expandFieldCodes(current, entry, arguments);
        }
        current.clear();
        inArgument = false;
        quoted = false;
      };
      const std::string_view exec = entry.exec;
      for (std::size_t index = 0; index < exec.size(); ++index) {
        const char character = exec[index];
        if (inQuotes) {
          if (character == '"') {
            inQuotes = false;
          } else if (character == '\\' && index + 1 < exec.size() && std::string_view("\"`$\\").contains(exec[index + 1])) {
            current += exec[++index];
          } else {
            current += character;
          }
          continue;
        }
        if (character == ' ' || character == '\t' || character == '\n') {
          finish();
          continue;
        }
        inArgument = true;
        if (character == '"') {
          inQuotes = true;
          quoted = true;
        } else {
          current += character;
        }
      }
      if (inQuotes) {
        return {};
      }
      finish();
      if (arguments.empty()) {
        return {};
      }
      std::string command;
      if (!entry.path.empty()) {
        command = "cd " + shellQuote(entry.path) + " 2>/dev/null; ";
      }
      command += "exec";
      for (const std::string& argument : arguments) {
        command += ' ';
        command += shellQuote(argument);
      }
      return command;
    }

#if UMBRIEL_HAS_SD_BUS
    constexpr const char* kTrayWatcher = "org.kde.StatusNotifierWatcher";

    // Polls for what the connection waits on: always its replies and signals, and room to write while it has
    // messages queued.
    void refreshBus(AppReopen::Bus& bus) {
      if (bus.bus == nullptr || bus.source == nullptr) {
        return;
      }
      const int events = sd_bus_get_events(bus.bus);
      uint32_t mask = WL_EVENT_READABLE;
      if (events > 0 && (events & POLLOUT) != 0) {
        mask |= WL_EVENT_WRITABLE;
      }
      wl_event_source_fd_update(bus.source, mask);
    }

    int onBusEvent(int /*fd*/, uint32_t mask, void* data) {
      auto& bus = *static_cast<AppReopen::Bus*>(data);
      int result = 0;
      do {
        result = sd_bus_process(bus.bus, nullptr);
      } while (result > 0);
      if (result < 0 || (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) != 0) {
        // The bus went away. Stop polling a descriptor that would only report that again.
        kLog.warn("lost a D-Bus connection: {}", result < 0 ? std::strerror(-result) : "hang-up");
        wl_event_source_remove(bus.source);
        bus.source = nullptr;
        return 0;
      }
      refreshBus(bus);
      return 0;
    }

    void watchBus(Server& server, AppReopen::Bus& bus) {
      const int fd = sd_bus_get_fd(bus.bus);
      if (fd < 0) {
        return;
      }
      bus.source =
          wl_event_loop_add_fd(wl_display_get_event_loop(server.display()), fd, WL_EVENT_READABLE, onBusEvent, &bus);
      refreshBus(bus);
    }

    int onPrepareForShutdown(sd_bus_message* message, void* data, sd_bus_error* /*error*/) {
      int start = 0;
      if (sd_bus_message_read(message, "b", &start) >= 0) {
        static_cast<AppReopen*>(data)->prepareForShutdown(start != 0);
      }
      return 0;
    }

    int onInhibitReply(sd_bus_message* reply, void* data, sd_bus_error* /*error*/) {
      auto* self = static_cast<AppReopen*>(data);
      if (sd_bus_message_is_method_error(reply, nullptr) > 0) {
        const sd_bus_error* error = sd_bus_message_get_error(reply);
        self->shutdownDelayFailed(error != nullptr && error->message != nullptr ? error->message : "refused");
        return 0;
      }
      int fd = -1;
      if (sd_bus_message_read(reply, "h", &fd) < 0 || fd < 0) {
        self->shutdownDelayFailed("the reply carried no lock");
        return 0;
      }
      // The reply owns the descriptor it carries. Keep a copy that launched applications do not inherit.
      self->shutdownDelayTaken(fcntl(fd, F_DUPFD_CLOEXEC, 3));
      return 0;
    }

    int onTrayOwnerChanged(sd_bus_message* message, void* data, sd_bus_error* /*error*/) {
      const char* name = nullptr;
      const char* previous = nullptr;
      const char* current = nullptr;
      if (sd_bus_message_read(message, "sss", &name, &previous, &current) >= 0
          && current != nullptr
          && current[0] != '\0') {
        static_cast<AppReopen*>(data)->trayReady();
      }
      return 0;
    }

    int onTrayQueried(sd_bus_message* reply, void* data, sd_bus_error* /*error*/) {
      int present = 0;
      if (sd_bus_message_is_method_error(reply, nullptr) <= 0
          && sd_bus_message_read(reply, "b", &present) >= 0
          && present != 0) {
        static_cast<AppReopen*>(data)->trayReady();
      }
      return 0;
    }
#endif
  } // namespace

  AppReopen::AppReopen(Server& server) : m_server(server) {
    if (const std::filesystem::path path = stateFile("reopen-apps"); !path.empty()) {
      const std::optional<PrivateStateFileContents> contents = readPrivateStateFile(path, kMaxChoiceBytes);
      if (!contents) {
        kLog.warn("ignoring {}: unreadable, or not a private file of this user", path.string());
      } else if (!contents->missing) {
        const std::string choice = trimmed(contents->bytes);
        if (choice == "on" || choice == "off") {
          m_choice = choice == "on";
        } else {
          kLog.warn("ignoring {}: it should say on or off", path.string());
        }
      }
    }
#if UMBRIEL_HAS_SD_BUS
    if (const int result = sd_bus_open_system(&m_system.bus); result < 0) {
      m_system.bus = nullptr;
      kLog.warn("cannot reach logind ({}); the open windows will not be noted at shutdown", std::strerror(-result));
      return;
    }
    if (const int result = sd_bus_match_signal_async(
            m_system.bus, &m_shutdownSlot, "org.freedesktop.login1", "/org/freedesktop/login1",
            "org.freedesktop.login1.Manager", "PrepareForShutdown", onPrepareForShutdown, nullptr, this
        );
        result < 0) {
      kLog.warn("cannot follow logind's shutdown announcements: {}", std::strerror(-result));
    }
    watchBus(m_server, m_system);
#else
    kLog.warn("this build has no sd-bus, so it cannot see a shutdown coming to note the open windows");
#endif
  }

  AppReopen::~AppReopen() {
    if (m_launchIdle != nullptr) {
      wl_event_source_remove(m_launchIdle);
    }
    if (m_expiryTimer != nullptr) {
      wl_event_source_remove(m_expiryTimer);
    }
    closeUserBus();
#if UMBRIEL_HAS_SD_BUS
    if (m_system.source != nullptr) {
      wl_event_source_remove(m_system.source);
    }
    sd_bus_slot_unref(m_shutdownSlot);
    sd_bus_close_unref(m_system.bus);
#endif
    releaseShutdownDelay();
  }

  bool AppReopen::enabled() const {
    return m_choice.value_or(config().general.reopenApps != Config::General::ReopenApps::Off);
  }

  bool AppReopen::remember(std::optional<bool> choice) {
    const std::filesystem::path path = stateFile("reopen-apps");
    if (path.empty()) {
      return false;
    }
    if (choice) {
      if (!writePrivateStateFile(path, *choice ? "on\n" : "off\n", ".reopen-apps-")) {
        kLog.warn("cannot write {}", path.string());
        return false;
      }
    } else {
      std::error_code error;
      std::filesystem::remove(path, error);
      if (error) {
        kLog.warn("cannot remove {}: {}", path.string(), error.message());
        return false;
      }
    }
    m_choice = choice;
    kLog.info(
        "the open windows are {}noted at a shutdown ({})", enabled() ? "" : "not ",
        m_choice ? "remembered choice" : "general.reopen_apps"
    );
    refresh();
    return true;
  }

  void AppReopen::refresh() {
    if (enabled() && !m_shuttingDown) {
      takeShutdownDelay();
    } else {
      releaseShutdownDelay();
    }
  }

  void AppReopen::takeShutdownDelay() {
#if UMBRIEL_HAS_SD_BUS
    if (m_system.bus == nullptr || m_delayFd >= 0 || m_delayPending) {
      return;
    }
    const int result = sd_bus_call_method_async(
        m_system.bus, nullptr, "org.freedesktop.login1", "/org/freedesktop/login1", "org.freedesktop.login1.Manager",
        "Inhibit", onInhibitReply, this, "ssss", "shutdown", "Umbriel", "Noting the open windows for the next start",
        "delay"
    );
    if (result < 0) {
      kLog.warn("cannot ask logind to wait at shutdown: {}", std::strerror(-result));
      return;
    }
    m_delayPending = true;
    refreshBus(m_system);
#endif
  }

  void AppReopen::shutdownDelayTaken(int fd) {
    m_delayPending = false;
    if (fd < 0) {
      kLog.warn("cannot keep logind's shutdown lock: {}", std::strerror(errno));
      return;
    }
    if (m_shuttingDown || !enabled()) {
      // The shutdown is under way, or the windows are no longer to be noted; a lock now would only hold it up.
      close(fd);
      return;
    }
    m_delayFd = fd;
  }

  void AppReopen::shutdownDelayFailed(std::string_view reason) {
    m_delayPending = false;
    kLog.warn("logind will not wait at shutdown for the open windows to be noted: {}", reason);
  }

  void AppReopen::releaseShutdownDelay() {
    if (m_delayFd >= 0) {
      close(m_delayFd);
      m_delayFd = -1;
    }
  }

  void AppReopen::prepareForShutdown(bool start) {
    if (!start) {
      // The shutdown was called off; the next one is noted afresh.
      m_shuttingDown = false;
      refresh();
      return;
    }
    if (!m_shuttingDown) {
      m_shuttingDown = true;
      if (enabled()) {
        save("shutdown or reboot");
      }
    }
    releaseShutdownDelay();
  }

  void AppReopen::sessionQuit() {
    if (!m_shuttingDown && enabled() && config().general.reopenApps == Config::General::ReopenApps::Always) {
      save("session-quit");
    }
  }

  void AppReopen::save(std::string_view reason) {
    const std::filesystem::path path = stateFile("reopen.json");
    if (path.empty()) {
      kLog.warn("cannot note the open windows: neither XDG_STATE_HOME nor HOME is set");
      return;
    }
    nlohmann::json windows = nlohmann::json::array();
    std::vector<std::string> applications;
    for (const auto& owned : m_server.views()) {
      View& view = *owned;
      const char* appId = view.appId();
      // Top-level windows only: a dialog belongs to its application's window.
      if (!view.mapped() || appId == nullptr || appId[0] == '\0' || view.shellParent() != nullptr) {
        continue;
      }
      const std::string_view id = appId;
      // Noctalia's own windows (the shell's settings, Umbriel's share picker) come back with the shell, not as
      // applications.
      if (id.starts_with("dev.noctalia.") || windows.size() >= kMaxWindows) {
        continue;
      }
      nlohmann::json window = nlohmann::json::object();
      window["app_id"] = std::string(id);
      Workspace* workspace = view.workspace();
      const WorkspaceGroup* group = workspace != nullptr ? workspace->group() : nullptr;
      const Output* output = group != nullptr ? group->output() : nullptr;
      // A scratchpad window comes back through its own rules; the others where they were.
      const bool placed = workspace != nullptr
          && !workspace->scratchpad()
          && output != nullptr
          && output->wlr() != nullptr
          && output->wlr()->name != nullptr;
      if (placed) {
        window["output"] = std::string(output->wlr()->name);
        window["workspace"] = workspace->index() + 1;
        if (workspace->named()) {
          window["workspace_name"] = workspace->name();
        }
      }
      window["floating"] = view.floating();
      window["maximized"] = view.scheduledMaximized();
      window["maximized_to_edges"] = view.maximizedToEdges();
      window["fullscreen"] = view.scheduledFullscreen();
      if (placed && view.floating() && !view.scheduledMaximized() && !view.scheduledFullscreen()) {
        const wlr_box usable = view.floatingUsableArea();
        const auto [width, height] = view.floatingSize();
        if (usable.width > 0 && usable.height > 0 && width > 0 && height > 0) {
          window["x"] = view.layoutTargetX() - usable.x;
          window["y"] = view.layoutTargetY() - usable.y;
          window["width"] = width;
          window["height"] = height;
        }
      }
      if (MasterStackLayout* layout = placed && view.tiled() ? workspace->masterLayout() : nullptr; layout != nullptr) {
        const std::vector<View*> order = layout->rowOrder();
        if (const auto found = std::ranges::find(order, &view); found != order.end()) {
          window["tile"] = found - order.begin();
          window["master_rows"] = layout->masterRows();
        }
      }
      windows.push_back(std::move(window));
      if (std::ranges::find(applications, id) == applications.end()) {
        applications.emplace_back(id);
      }
    }
    nlohmann::json root = nlohmann::json::object();
    root["version"] = 1;
    root["windows"] = std::move(windows);
    // Application IDs come from clients; replace whatever is not UTF-8 rather than fail on it.
    const std::string bytes = root.dump(2, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
    if (!writePrivateStateFile(path, bytes, ".reopen-")) {
      kLog.warn("cannot write {}", path.string());
      return;
    }
    kLog.info(
        "noted {} open window(s) of {} application(s) for the next start ({})", root["windows"].size(),
        applications.size(), reason
    );
  }

  void AppReopen::restore() {
    const std::filesystem::path path = stateFile("reopen.json");
    if (path.empty()) {
      return;
    }
    const std::optional<PrivateStateFileContents> contents = readPrivateStateFile(path, kMaxStateBytes);
    if (!contents) {
      kLog.warn("ignoring {}: unreadable, or not a private file of this user", path.string());
      return;
    }
    if (contents->missing) {
      return;
    }
    // The notes are used once, whatever comes of them.
    std::error_code removeError;
    std::filesystem::remove(path, removeError);
    const nlohmann::json data = nlohmann::json::parse(contents->bytes, nullptr, false);
    const auto list = data.is_object() ? data.find("windows") : data.cend();
    if (list == data.cend() || !list->is_array()) {
      kLog.warn("ignoring {}: it holds no list of windows", path.string());
      return;
    }
    for (const nlohmann::json& item : *list) {
      if (m_notes.size() >= kMaxWindows) {
        break;
      }
      if (!item.is_object()) {
        continue;
      }
      Note note;
      note.appId = stringField(item, "app_id");
      if (note.appId.empty()) {
        continue;
      }
      note.output = stringField(item, "output");
      note.workspaceName = stringField(item, "workspace_name");
      note.workspace = static_cast<std::size_t>(intField(item, "workspace", 0, 0, kMaxWorkspacePosition));
      note.floating = boolField(item, "floating");
      note.width = intField(item, "width", 0, 0, kMaxExtent);
      note.height = intField(item, "height", 0, 0, kMaxExtent);
      note.x = intField(item, "x", 0, -kMaxExtent, kMaxExtent);
      note.y = intField(item, "y", 0, -kMaxExtent, kMaxExtent);
      note.box = note.floating && note.width > 0 && note.height > 0 && item.contains("x") && item.contains("y");
      note.maximized = boolField(item, "maximized");
      note.maximizedToEdges = boolField(item, "maximized_to_edges");
      note.fullscreen = boolField(item, "fullscreen");
      note.tile = intField(item, "tile", -1, -1, static_cast<int>(kMaxWindows));
      note.masterRows = intField(item, "master_rows", 0, 0, static_cast<int>(kMaxWindows));
      m_notes.push_back(std::move(note));
    }
    if (m_notes.empty()) {
      return;
    }
    kLog.info("reopening {} window(s) once the tray is up", m_notes.size());
    waitForTray();
  }

  void AppReopen::waitForTray() {
    m_trayTimer = wl_event_loop_add_timer(wl_display_get_event_loop(m_server.display()), onTrayTimeout, this);
    if (m_trayTimer == nullptr) {
      scheduleLaunch();
      return;
    }
    wl_event_source_timer_update(m_trayTimer, kTrayWaitMs);
#if UMBRIEL_HAS_SD_BUS
    if (sd_bus_open_user(&m_user.bus) < 0) {
      m_user.bus = nullptr;
      scheduleLaunch();
      return;
    }
    const std::string match = std::format(
        "type='signal',sender='org.freedesktop.DBus',path='/org/freedesktop/DBus',interface='org.freedesktop.DBus',"
        "member='NameOwnerChanged',arg0='{}'",
        kTrayWatcher
    );
    if (sd_bus_add_match_async(m_user.bus, &m_traySlot, match.c_str(), onTrayOwnerChanged, nullptr, this) < 0
        || sd_bus_call_method_async(
               m_user.bus, nullptr, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
               "NameHasOwner", onTrayQueried, this, "s", kTrayWatcher
           )
            < 0) {
      scheduleLaunch();
      return;
    }
    watchBus(m_server, m_user);
#else
    scheduleLaunch();
#endif
  }

  int AppReopen::onTrayTimeout(void* data) {
    kLog.info("no tray after {} s; reopening the applications without it", kTrayWaitMs / 1000);
    static_cast<AppReopen*>(data)->scheduleLaunch();
    return 0;
  }

  void AppReopen::trayReady() { scheduleLaunch(); }

  // From an idle callback, so the launch never runs inside a bus callback it then closes.
  void AppReopen::scheduleLaunch() {
    if (m_launchIdle != nullptr || m_notes.empty()) {
      return;
    }
    m_launchIdle = wl_event_loop_add_idle(wl_display_get_event_loop(m_server.display()), onLaunchIdle, this);
  }

  void AppReopen::onLaunchIdle(void* data) {
    auto* self = static_cast<AppReopen*>(data);
    // An idle source runs once and is gone.
    self->m_launchIdle = nullptr;
    self->launch();
  }

  void AppReopen::closeUserBus() {
    if (m_trayTimer != nullptr) {
      wl_event_source_remove(m_trayTimer);
      m_trayTimer = nullptr;
    }
#if UMBRIEL_HAS_SD_BUS
    if (m_user.source != nullptr) {
      wl_event_source_remove(m_user.source);
      m_user.source = nullptr;
    }
    m_traySlot = sd_bus_slot_unref(m_traySlot);
    m_user.bus = sd_bus_close_unref(m_user.bus);
#endif
  }

  void AppReopen::launch() {
    closeUserBus();
    std::vector<Note> notes = std::move(m_notes);
    m_notes.clear();
    if (m_server.stopping()) {
      return;
    }
    // Each application starts once; its windows take their notes in the order they were noted.
    std::vector<Pending> applications;
    const Clock::time_point deadline = Clock::now() + std::chrono::milliseconds(kFirstWindowWaitMs);
    for (Note& note : notes) {
      auto application =
          std::ranges::find_if(applications, [&note](const Pending& pending) { return pending.appId == note.appId; });
      if (application == applications.end()) {
        applications.push_back({.appId = note.appId, .notes = {}, .deadline = deadline});
        application = applications.end() - 1;
      }
      application->notes.push_back(std::move(note));
    }
    std::vector<WorkspaceGroup*> groups;
    for (Pending& application : applications) {
      const std::string& appId = application.appId;
      const bool open = std::ranges::any_of(m_server.views(), [&appId](const auto& view) {
        return view->mapped() && view->appId() != nullptr && appId == view->appId();
      });
      if (open) {
        kLog.info("not reopening {}: it is open already", appId);
        continue;
      }
      const std::optional<DesktopEntry> entry = desktopEntryFor(appId);
      if (!entry) {
        kLog.warn("not reopening {}: no desktop entry for it", appId);
        continue;
      }
      // Entries hidden from launchers (portals, helpers) and terminal programs stay closed.
      if (entry->type != "Application" || entry->noDisplay || entry->hidden || entry->terminal || !installed(*entry)) {
        kLog.info("not reopening {}: {} is not an entry to launch", appId, entry->file.string());
        continue;
      }
      const std::string command = launchCommand(*entry);
      if (command.empty()) {
        kLog.warn("not reopening {}: {} has no usable Exec line", appId, entry->file.string());
        continue;
      }
      // Every window's workspace is made now, in order, and held until the window comes.
      for (Note& note : application.notes) {
        if (Workspace* target = destination(note); target != nullptr) {
          note.anchor = target->reserveForLaunch();
          if (std::ranges::find(groups, target->group()) == groups.end()) {
            groups.push_back(target->group());
          }
        }
      }
      const Note& first = application.notes.front();
      Workspace* workspace = first.anchor != nullptr ? first.anchor->workspace : nullptr;
      kLog.info(
          "reopening {} with {} window(s), the first on {}", appId, application.notes.size(),
          workspace != nullptr ? std::format("{} workspace {}", first.output, first.workspace) : "the pointer's output"
      );
      const std::string description = std::format("{} (reopened)", appId);
      m_server.spawn(command.c_str(), description.c_str(), true, false, workspace);
      m_pending.push_back(std::move(application));
    }
    // Workspaces made for the windows leave the visible list until their windows arrive.
    for (WorkspaceGroup* group : groups) {
      group->reconcileDynamic();
    }
    armExpiry();
  }

  void AppReopen::expire() {
    const Clock::time_point now = Clock::now();
    std::vector<WorkspaceGroup*> groups;
    std::erase_if(m_pending, [now, &groups](const Pending& pending) {
      if (pending.deadline > now) {
        return false;
      }
      kLog.info("{}: {} noted window(s) did not open in time", pending.appId, pending.notes.size());
      for (const Note& note : pending.notes) {
        Workspace* workspace = note.anchor != nullptr ? note.anchor->workspace : nullptr;
        if (workspace != nullptr && std::ranges::find(groups, workspace->group()) == groups.end()) {
          groups.push_back(workspace->group());
        }
      }
      return true;
    });
    // The workspaces held for those windows go, if nothing else came to them.
    if (!m_server.stopping()) {
      for (WorkspaceGroup* group : groups) {
        group->reconcileDynamic();
      }
    }
    if (m_pending.empty() && m_claims.empty()) {
      m_tiles.clear();
    }
    armExpiry();
  }

  void AppReopen::armExpiry() {
    if (m_pending.empty()) {
      if (m_expiryTimer != nullptr) {
        wl_event_source_timer_update(m_expiryTimer, 0);
      }
      return;
    }
    if (m_expiryTimer == nullptr) {
      m_expiryTimer = wl_event_loop_add_timer(wl_display_get_event_loop(m_server.display()), onExpiryTimer, this);
      if (m_expiryTimer == nullptr) {
        return;
      }
    }
    const Clock::time_point next = std::ranges::min_element(m_pending, {}, &Pending::deadline)->deadline;
    const auto wait = std::chrono::ceil<std::chrono::milliseconds>(next - Clock::now()).count();
    wl_event_source_timer_update(m_expiryTimer, static_cast<int>(std::clamp<long long>(wait, 1, kFirstWindowWaitMs)));
  }

  int AppReopen::onExpiryTimer(void* data) {
    static_cast<AppReopen*>(data)->expire();
    return 0;
  }

  void AppReopen::claim(View& view) {
    if (m_pending.empty() || view.m_hasEverMapped || claimOf(view) != nullptr) {
      return;
    }
    const char* appId = view.appId();
    if (appId == nullptr || appId[0] == '\0' || view.openingParented() || view.shellParent() != nullptr) {
      return;
    }
    expire();
    const auto pending =
        std::ranges::find_if(m_pending, [appId](const Pending& candidate) { return candidate.appId == appId; });
    if (pending == m_pending.end()) {
      return;
    }
    Note note = std::move(pending->notes.front());
    pending->notes.erase(pending->notes.begin());
    if (pending->notes.empty()) {
      m_pending.erase(pending);
    } else {
      pending->deadline = Clock::now() + std::chrono::milliseconds(kNextWindowWaitMs);
    }
    // The workspace, as an activation token would give it, unless one does already: an application's first window
    // usually holds the token it was started with, for this same workspace.
    if (!view.m_launchPlacementPending) {
      std::shared_ptr<WorkspaceLaunchAnchor> anchor = note.anchor;
      if (anchor == nullptr || anchor->workspace == nullptr) {
        // Its output came back, say, since the launch.
        Workspace* target = destination(note);
        anchor = target != nullptr ? target->reserveForLaunch() : nullptr;
      }
      Workspace* workspace = anchor != nullptr ? anchor->workspace : nullptr;
      if (workspace != nullptr) {
        WorkspaceGroup* group = workspace->group();
        const std::string token = std::format("umbriel-reopen-{}", ++m_placements);
        if (view.assignLaunchOrigin(token, std::move(anchor), kPlacementTimeoutMs, {}, false) && !m_server.stopping()) {
          group->reconcileDynamic();
        }
      }
    }
    kLog.info(
        "{} opens as noted: {}{}{}{}{}", appId,
        note.output.empty() ? std::string("where it is put") : std::format("{} workspace {}", note.output, note.workspace),
        note.box ? std::format(", floating {}x{} at {},{}", note.width, note.height, note.x, note.y)
                 : (note.floating ? ", floating" : ""),
        note.tile >= 0 ? std::format(", tile {}", note.tile + 1) : "", note.maximized ? ", maximized" : "",
        note.fullscreen ? ", fullscreen" : ""
    );
    m_claims.push_back({.view = &view, .note = std::move(note)});
    armExpiry();
  }

  const AppReopen::Claim* AppReopen::claimOf(const View& view) const {
    const auto found = std::ranges::find(m_claims, &view, &Claim::view);
    return found != m_claims.end() ? &*found : nullptr;
  }

  const AppReopen::Tile* AppReopen::tileOf(const View* view) const {
    const auto found = std::ranges::find(m_tiles, view, &Tile::view);
    return found != m_tiles.end() ? &*found : nullptr;
  }

  bool AppReopen::applyNote(const View& view, ResolvedWindowRule& rule) const {
    const Claim* claim = claimOf(view);
    if (claim == nullptr) {
      return false;
    }
    const Note& note = claim->note;
    rule.defaultFloating = note.floating;
    if (note.box) {
      rule.defaultFloatingWidthPx = note.width;
      rule.defaultFloatingHeightPx = note.height;
      rule.defaultPosition = WindowPosition{.x = note.x, .y = note.y, .anchor = WindowPositionAnchor::TopLeft};
    }
    rule.defaultMaximize = note.maximized;
    rule.defaultMaximizeToEdges = note.maximizedToEdges;
    rule.defaultFullscreen = note.fullscreen;
    return true;
  }

  void AppReopen::opened(View& view) {
    const auto claim = std::ranges::find(m_claims, &view, &Claim::view);
    if (claim == m_claims.end()) {
      return;
    }
    const Note note = std::move(claim->note);
    m_claims.erase(claim);
    Workspace* workspace = view.workspace();
    MasterStackLayout* layout = workspace != nullptr && note.tile >= 0 && view.tiled() ? workspace->masterLayout() : nullptr;
    if (layout != nullptr && layout->columnOf(&view) >= 0) {
      placeTile(view, *layout, note);
      workspace->markArrange();
    }
    expire();
  }

  // Among the tiles reopened before it, a tile goes before the first noted after it, else after the last noted before
  // it; the master area takes the tiles noted in it, beside any the user had there. The tiles that are not reopened
  // keep their order.
  void AppReopen::placeTile(View& view, MasterStackLayout& layout, const Note& note) {
    const bool master = note.tile < note.masterRows;
    const std::vector<View*> order = layout.rowOrder();
    const std::size_t masterArea = layout.masterRows();
    std::size_t others = 0;
    std::size_t masterRows = master ? 1 : 0;
    std::optional<std::size_t> before;
    std::optional<std::size_t> after;
    for (std::size_t position = 0; position < order.size(); ++position) {
      if (order[position] == &view) {
        continue;
      }
      const std::size_t place = others++;
      const Tile* tile = tileOf(order[position]);
      if (tile == nullptr) {
        masterRows += position < masterArea ? 1 : 0;
        continue;
      }
      masterRows += tile->master ? 1 : 0;
      if (tile->tile > note.tile && !before) {
        before = place;
      }
      if (tile->tile < note.tile) {
        after = place + 1;
      }
    }
    m_tiles.push_back({.view = &view, .tile = note.tile, .master = master});
    // The first of its workspace's tiles to come back stays where the layout put it.
    if (before || after) {
      layout.placeAt(&view, before ? *before : *after, masterRows);
    }
  }

  void AppReopen::forget(const View& view) {
    std::erase_if(m_claims, [&view](const Claim& claim) { return claim.view == &view; });
    std::erase_if(m_tiles, [&view](const Tile& tile) { return tile.view == &view; });
  }

  Workspace* AppReopen::destination(const Note& note) const {
    Output* output = note.output.empty() ? nullptr : m_server.outputFromName(note.output);
    WorkspaceGroup* group = output != nullptr ? output->workspaceGroup() : nullptr;
    if (group == nullptr) {
      return nullptr;
    }
    if (!note.workspaceName.empty()) {
      if (Workspace* named = group->workspaceNamed(note.workspaceName)) {
        return named;
      }
    }
    if (note.workspace == 0) {
      return group->active();
    }
    const std::size_t index = note.workspace - 1;
    // A dynamic output lost its empty workspaces with the last session: make the missing ones again. Those left empty
    // go away as usual, so the reopened windows keep their order, without the gaps.
    while (group->dynamic() && group->workspaceAt(index) == nullptr) {
      if (group->insertDynamicWorkspace(group->workspaceCount()) == nullptr) {
        break;
      }
    }
    Workspace* workspace = group->workspaceAtClamped(index);
    return workspace != nullptr ? workspace : group->active();
  }

  void Server::syncAppReopen(bool startup) {
    if (m_nested) {
      m_appReopen.reset();
      return;
    }
    if (m_appReopen == nullptr) {
      m_appReopen = std::make_unique<AppReopen>(*this);
      if (startup) {
        m_appReopen->restore();
      }
    }
    m_appReopen->refresh();
  }

  nlohmann::json IpcCommands::reopenApps(Server& server, IpcArgs args) {
    AppReopen* reopen = server.appReopen();
    if (reopen == nullptr) {
      return nlohmann::json{{"err", "a nested session reopens nothing"}};
    }
    const std::string_view word = args.size() == 1 ? std::string_view(args.front()) : std::string_view{};
    if (word == "on" || word == "off" || word == "default") {
      if (!reopen->remember(word == "default" ? std::nullopt : std::optional<bool>(word == "on"))) {
        return nlohmann::json{{"err", "cannot keep the choice in the state directory"}};
      }
    } else if (word != "status") {
      return nlohmann::json{{"err", "expected on, off, default or status"}};
    }
    return nlohmann::json{{"ok", {{"reopen", reopen->enabled()}, {"remembered", reopen->remembered()}}}};
  }

} // namespace umbriel
