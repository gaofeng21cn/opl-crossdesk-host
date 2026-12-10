// SPDX-License-Identifier: GPL-3.0-only

#include <SDL3/SDL.h>
#include <openssl/crypto.h>
#include <openssl/rand.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstring>
#include <ctime>
#include <iterator>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#include "platform/windows/winrt_apartment.h"
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <ApplicationServices/ApplicationServices.h>
#include <CoreGraphics/CoreGraphics.h>
#endif

#include "SimpleIni.h"
#include "credential_cache.h"
#include "filesystem_utf8.h"
#include "private_file.h"
#include "rd_log.h"
#include "runtime/gui_runtime.h"

namespace crossdesk {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

#ifdef _WIN32
std::atomic<bool> stop_requested{false};

BOOL WINAPI ConsoleControl(DWORD event) {
  if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT &&
      event != CTRL_CLOSE_EVENT && event != CTRL_LOGOFF_EVENT &&
      event != CTRL_SHUTDOWN_EVENT) return FALSE;
  stop_requested = true;
  // Windows terminates the process when a close handler returns.
  if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT) Sleep(INFINITE);
  return TRUE;
}

void InstallSignalHandlers() {
  if (!SetConsoleCtrlHandler(ConsoleControl, TRUE))
    throw std::runtime_error("Cannot install console handler");
}
#else
volatile std::sig_atomic_t stop_requested = 0;

void Stop(int) { stop_requested = 1; }

void InstallSignalHandlers() {
  struct sigaction action{};
  action.sa_handler = Stop;
  sigemptyset(&action.sa_mask);
  if (sigaction(SIGINT, &action, nullptr) != 0 ||
      sigaction(SIGTERM, &action, nullptr) != 0)
    throw std::runtime_error("Cannot install signal handlers");
}
#endif

class DataDirectoryLock {
 public:
  explicit DataDirectoryLock(const fs::path& path) {
#ifdef _WIN32
    handle_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0,
                         nullptr, OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle_ != INVALID_HANDLE_VALUE) return;
#else
    fd_ = open(path.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd_ >= 0 && flock(fd_, LOCK_EX | LOCK_NB) == 0) return;
    if (fd_ >= 0) close(fd_);
#endif
    throw std::runtime_error("Cannot lock data directory; check for another host");
  }
  ~DataDirectoryLock() {
#ifdef _WIN32
    CloseHandle(handle_);
#else
    close(fd_);
#endif
  }
  DataDirectoryLock(const DataDirectoryLock&) = delete;
  DataDirectoryLock& operator=(const DataDirectoryLock&) = delete;

 private:
#ifdef _WIN32
  HANDLE handle_;
#else
  int fd_;
#endif
};

template <typename Buffer>
struct WipeOnExit {
  Buffer& buffer;
  ~WipeOnExit() { OPENSSL_cleanse(buffer.data(), buffer.size() * sizeof(*buffer.data())); }
};

constexpr std::string_view kAlphaNumeric =
    "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";

bool ValidPassword(std::string_view password) {
  return password.size() == 6 && password.find_first_not_of(kAlphaNumeric) == password.npos;
}

bool ValidIdentity(std::string_view identity) {
  return identity.size() == 16 && identity[9] == '@' &&
      identity.substr(0, 9).find_first_not_of("0123456789") == identity.npos &&
      ValidPassword(identity.substr(10));
}

std::string Utf8(const fs::path& path) {
  const auto utf8 = path.u8string();
  return {utf8.begin(), utf8.end()};
}

int ParsePort(std::string_view input) {
  int port = 0;
  const auto result = std::from_chars(input.data(), input.data() + input.size(), port);
  if (result.ec != std::errc{} || result.ptr != input.data() + input.size() ||
      port < 1 || port > 65535)
    throw std::invalid_argument("Server port must be between 1 and 65535");
  return port;
}

struct Options {
  fs::path data_dir, status_file, password_file;
  std::string server;
  int port = 0;
  std::array<char, 6> password{};
  bool password_stdin = false, status_json = false, include_secret = false;
};

void CopyPassword(Options& options, std::string_view value) {
  if (!ValidPassword(value))
    throw std::invalid_argument("Password must be exactly six ASCII letters or digits");
  std::copy(value.begin(), value.end(), options.password.begin());
}

void ReadPassword(Options& options, std::istream& input) {
  std::array<char, 9> buffer{};
  WipeOnExit wipe{buffer};
  // Bound the amount of plaintext accepted from a pipe or file.
  input.getline(buffer.data(), buffer.size());
  if (input.bad() || input.fail())
    throw std::invalid_argument("Cannot read a six-character password");
  std::string_view value(buffer.data(),
      static_cast<size_t>(input.gcount() - (input.eof() ? 0 : 1)));
  if (!value.empty() && value.back() == '\r') value.remove_suffix(1);
  CopyPassword(options, value);
}

void ParseOptions(Options& options, int argc, char** argv) {
  bool password_source = false;
  for (int index = 1; index < argc; ++index) {
    const std::string_view flag(argv[index]);
    const auto value = [&]() -> char* {
      if (++index == argc || !*argv[index]) throw std::invalid_argument("Missing option value");
      return argv[index];
    };
    if (flag == "--data-dir") options.data_dir = PathFromUtf8(value());
    else if (flag == "--status-file") options.status_file = PathFromUtf8(value());
    else if (flag == "--server" || flag == "--server-host") options.server = value();
    else if (flag == "--server-port") options.port = ParsePort(value());
    else if (flag == "--status-json") options.status_json = true;
    else if (flag == "--include-secret") options.include_secret = true;
    else if (flag == "--password" || flag == "--password-stdin" || flag == "--password-file") {
      if (password_source) throw std::invalid_argument("Choose one password source");
      password_source = true;
      if (flag == "--password") {
        char* arg = value();
        std::string_view password(arg);
        const bool valid = ValidPassword(password);
        if (valid) CopyPassword(options, password);
        OPENSSL_cleanse(arg, password.size());
        if (!valid) throw std::invalid_argument("Password must be exactly six ASCII letters or digits");
      } else if (flag == "--password-stdin") {
        options.password_stdin = true;
      } else {
        options.password_file = PathFromUtf8(value());
      }
    } else {
      throw std::invalid_argument("Unknown option; see --help");
    }
  }
  if (options.data_dir.empty()) throw std::invalid_argument("--data-dir is required");
  if (options.status_json && (password_source || !options.server.empty() || options.port))
    throw std::invalid_argument("--status-json reads existing state");
  if (options.include_secret && !options.status_json)
    throw std::invalid_argument("--include-secret requires --status-json");
  options.data_dir = fs::absolute(options.data_dir).lexically_normal();
  if (options.data_dir.filename().empty()) options.data_dir = options.data_dir.parent_path();
  options.status_file = options.status_file.empty()
      ? options.data_dir / "status.json" : fs::absolute(options.status_file).lexically_normal();
  if (options.status_file == options.data_dir / "config.ini" ||
      options.status_file == options.data_dir / ".host.lock")
    throw std::invalid_argument("Status path overlaps host state");
}

Json Permissions() {
#ifdef __APPLE__
  return {{"screenRecording", CGPreflightScreenCaptureAccess()},
          {"accessibility", AXIsProcessTrusted() != 0}};
#else
  return {{"screenRecording", true}, {"accessibility", true}};
#endif
}

Json Status(const Options& options, const std::string& host, int port, bool self_hosted) {
  return {{"ok", true}, {"running", false}, {"connected", false}, {"deviceId", ""},
          {"serverHost", host}, {"serverPort", port},
          {"selfHosted", self_hosted}, {"hasPassword", false}, {"passwordApplied", false},
          {"dataDir", Utf8(options.data_dir)}, {"version", CROSSDESK_VERSION},
          {"pid", 0}, {"permissions", Permissions()}, {"updatedAt", nullptr}};
}

std::string Timestamp() {
  const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
  std::tm utc{};
#ifdef _WIN32
  gmtime_s(&utc, &now);
#else
  gmtime_r(&now, &utc);
#endif
  char value[24]{};
  std::strftime(value, sizeof(value), "%Y-%m-%dT%H:%M:%SZ", &utc);
  return value;
}

int ReadStatus(const Options& options) {
  // Read just the endpoint. ConfigCenter also validates desktop preferences
  // and can initialize the file logger when reporting invalid values.
  std::ifstream config_input(options.data_dir / "config.ini", std::ios::binary);
  CSimpleIniA ini;
  ini.SetUnicode(true);
  if (config_input) {
    const std::string text{std::istreambuf_iterator<char>(config_input), {}};
    ini.LoadData(text);
  }
  constexpr auto section = "Settings";
  const bool self_hosted = ini.GetBoolValue(section, "enable_self_hosted", false);
  const ConfigCenter defaults("", ConfigCenter::LoadMode::ReadOnly);
  Json status = Status(options,
      self_hosted ? ini.GetValue(section, "signal_server_host", "") : defaults.GetDefaultServerHost(),
      self_hosted ? static_cast<int>(ini.GetLongValue(section, "signal_server_port", 0))
                  : defaults.GetDefaultSignalServerPort(),
      self_hosted);
  std::ifstream input(options.status_file, std::ios::binary);
  if (input) {
    const Json saved = Json::parse(input, nullptr, false);
    if (saved.is_object() && saved.contains("dataDir")) {
      std::error_code ec;
      const auto saved_dir = saved["dataDir"].is_string()
          ? PathFromUtf8(saved["dataDir"].get_ref<const std::string&>()) : fs::path{};
      if (fs::equivalent(options.data_dir, saved_dir, ec) &&
          saved.value("serverHost", Json{}) == status["serverHost"] &&
          saved.value("serverPort", Json{}) == status["serverPort"] &&
          saved.value("selfHosted", Json{}) == status["selfHosted"]) {
        for (const auto* key : {"ok", "running", "connected", "deviceId", "hasPassword",
                               "passwordApplied", "version", "pid", "updatedAt"}) {
          const auto field = saved.find(key);
          if (field != saved.end() && (field->type() == status[key].type() ||
              (std::string_view(key) == "pid" && field->is_number_integer()) ||
              (std::string_view(key) == "updatedAt" && field->is_string()))) status[key] = *field;
        }
      }
    }
  }
  if (options.include_secret && status["hasPassword"] == true) {
    credential_cache::CacheV3 cache{};
    struct ClearCache {
      credential_cache::CacheV3& cache;
      ~ClearCache() { OPENSSL_cleanse(&cache, sizeof(cache)); }
    } clear{cache};
    std::ifstream cache_file(options.data_dir / "cache" / "secure_cache_v3.enc", std::ios::binary);
    if (cache_file.read(reinterpret_cast<char*>(&cache), sizeof(cache)) &&
        credential_cache::Valid(cache)) {
      const char* stored = self_hosted ? cache.base.self_hosted_id : cache.base.client_id_with_password;
      const std::string_view identity(stored, 16);
      if (stored[16] == '\0' && ValidIdentity(identity) &&
          status["deviceId"].is_string() &&
          status["deviceId"].get_ref<const std::string&>() == identity.substr(0, 9)) {
        auto& password = status["password"] = identity.substr(10);
        WipeOnExit wipe{password.get_ref<std::string&>()};
        auto output = status.dump();
        WipeOnExit wipe_output{output};
        std::cout << output << '\n';
        return 0;
      }
    }
  }
  std::cout << status.dump() << '\n';
  return 0;
}

std::string PasswordRequestId() {
  std::array<unsigned char, 16> bytes{};
  if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1)
    throw std::runtime_error("Cannot generate password request ID");
  std::string id;
  for (const auto byte : bytes) {
    constexpr char hex[] = "0123456789abcdef";
    id.push_back(hex[byte >> 4]);
    id.push_back(hex[byte & 15]);
  }
  return id;
}

class HeadlessHost final : private GuiRuntime {
 public:
  explicit HeadlessHost(const Options& options) : options_(options) {}

  int Run() {
    path_manager_ = std::make_unique<PathManager>("CrossDesk", options_.data_dir);
    const auto cache = path_manager_->GetCachePath();
    const auto logs = path_manager_->GetLogPath();
    private_file::EnsureDirectory(cache);
    private_file::EnsureDirectory(logs);
    private_file::EnsureDirectory(options_.data_dir / "received-files");
    cache_path_ = Utf8(cache);
    dll_log_path_ = exec_log_path_ = Utf8(logs);
    config_center_ = std::make_unique<ConfigCenter>(Utf8(options_.data_dir / "config.ini"));
    if (!options_.server.empty()) {
      MiniRtcSignalServerAddress address{};
      if (MiniRtcParseSignalServerAddress(options_.server.data(), options_.server.size(), &address) != 0 ||
          config_center_->SetServerEndpoint(std::string(address.host) + address.target,
              options_.port ? options_.port : (address.port ? address.port : 443)) != 0 ||
          config_center_->SetSelfHosted(true) != 0)
        throw std::runtime_error("Cannot configure signaling endpoint");
    } else if (options_.port) {
      if (config_center_->SetServerPort(options_.port) != 0 || config_center_->SetSelfHosted(true) != 0)
        throw std::runtime_error("Cannot configure signaling port");
    }
    if (!IdConnectionsAllowed())
      throw std::runtime_error("ID connections are disabled in config.ini");

    InitializeTrustedDevices(cache / "trusted-devices");
    if (!trusted_devices_) throw std::runtime_error("Cannot initialize the local device identity");
    settings_.Load();
    settings_.SelectHistoryServer();
    SyncPrivacyScreenSettings();
    devices_.Initialize();
    clipboard_.Initialize(config_center_->IsClipboardSyncEnabled());
    PublishStatus(true);

    try {
      while (!stop_requested) {
        HandleSessionCleanup();
        UpdatePassword();
        const auto now = Clock::now();
        if (!peer_ && !connection_peer_cleanup_.valid() && now >= next_connect_) {
          next_connect_ = now + 1s;
          if (CreateConnectionPeer() != 0) CloseConnectionPeer();
        }
        TickControllerTrust();
        HandlePrivacy();
        HandleScreenLock();
        ProcessAutomationRequests();
        TickMicrophone();
        devices_.UpdateInteractions();
        clipboard_.ApplyPendingRemoteText();
        clipboard_.HandleLocalUpdate(ClipboardController::LocalUpdate::Poll);
#ifdef _WIN32
        MSG message{};
        for (int count = 0; count < 64 && PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE); ++count) {
          TranslateMessage(&message);
          DispatchMessageW(&message);
        }
#elif defined(__APPLE__)
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0, true);
#endif
        if (now >= next_status_check_) {
          PublishStatus(true);
          next_status_check_ = now + 250ms;
        }
        std::this_thread::sleep_for(16ms);
      }
    } catch (...) {
      Shutdown();
      throw;
    }
    Shutdown();
    return 0;
  }

 private:
  void Shutdown() {
    BeginShutdown();
    while (!ShutdownDrained()) std::this_thread::sleep_for(16ms);
    remote_input_.Stop();
    keyboard_.ReleaseAllRemotePressedKeys("headless_host_exit");
    clipboard_.Shutdown();
    devices_.DestroyDevices();
    devices_.DestroyFactories();
    privacy_.Shutdown();
    HandleScreenLock();
    PublishStatus(false);
  }

  void PublishStatus(bool running) {
    std::string identity = settings_.ActiveIdentity();
    WipeOnExit wipe{identity};
    const bool has_password = ValidIdentity(identity);
    const bool connected = running && signal_connected_.load() && has_password;
    const bool self_hosted = config_center_->IsSelfHosted();
    Json status = Status(options_,
        self_hosted ? config_center_->GetSignalServerHost() : config_center_->GetDefaultServerHost(),
        self_hosted ? config_center_->GetSignalServerPort() : config_center_->GetDefaultSignalServerPort(),
        self_hosted);
    status["running"] = running;
    status["connected"] = connected;
    status["deviceId"] = has_password ? identity.substr(0, 9) : "";
    status["hasPassword"] = has_password;
    status["passwordApplied"] = has_password && confirmed_ &&
        (options_.password[0] == '\0' || std::string_view(identity).substr(10) == DesiredPassword());
#ifdef _WIN32
    status["pid"] = GetCurrentProcessId();
#else
    status["pid"] = getpid();
#endif
    const auto now = Clock::now();
    if (status == published_status_ && now < next_heartbeat_) return;
    try {
      auto snapshot = status;
      snapshot["updatedAt"] = Timestamp();
      private_file::Write(options_.status_file, snapshot.dump() + "\n");
      published_status_ = std::move(status);
      next_heartbeat_ = now + 5s;
      status_error_ = false;
    } catch (const std::exception&) {
      if (!status_error_) LOG_WARN("Cannot publish host status");
      status_error_ = true;
    }
  }

  std::string_view DesiredPassword() const {
    return {options_.password.data(), options_.password.size()};
  }

  void SubmitPasswordChange(const std::string& id, std::string_view password, bool recovery) {
    {
      std::lock_guard lock(password_change_mutex_);
      password_change_pending_ = true;
      password_change_recovery_ = recovery;
      password_change_requested_at_ = Clock::now();
      pending_password_change_request_id_ = id;
    }
    Json request = {{"type", "change_password"}, {"request_id", id}, {"new_password", password}};
    WipeOnExit wipe_json{request["new_password"].get_ref<std::string&>()};
    std::string payload = request.dump();
    WipeOnExit wipe_payload{payload};
    if (PeerSendSignalMessage(peer_, payload.data(), payload.size()) != 0) {
      std::lock_guard lock(password_change_mutex_);
      password_change_succeeded_ = false;
      password_change_result_uncertain_ = true;
      password_change_result_ready_ = true;
    }
  }

  void UpdatePassword() {
    bool finished = false, succeeded = false, uncertain = false;
    CredentialRecoveryAction action;
    {
      std::lock_guard lock(password_change_mutex_);
      if (password_change_pending_) {
        if (!password_change_result_ready_ && Clock::now() - password_change_requested_at_ < 10s)
          return;
        finished = true;
        succeeded = password_change_result_ready_ && password_change_succeeded_;
        uncertain = !password_change_result_ready_ || password_change_result_uncertain_;
        password_change_pending_ = password_change_recovery_ = password_change_result_ready_ =
            password_change_succeeded_ = password_change_result_uncertain_ = false;
        pending_password_change_request_id_.clear();
        OPENSSL_cleanse(password_change_error_.data(), password_change_error_.size());
        password_change_error_.clear();
      }
      action = std::exchange(credential_recovery_action_, CredentialRecoveryAction::Idle);
    }

    if (finished) {
      if (succeeded) {
        if (!settings_.PromotePendingPasswordChange())
          LOG_WARN("Password accepted; durable recovery record retained");
        confirmed_ = false;
        CloseConnectionPeer();
        next_connect_ = Clock::now();
      } else if (uncertain) {
        confirmed_ = false;
        CloseConnectionPeer();
        next_connect_ = Clock::now() + 1s;
      } else {
        if (!settings_.ClearPendingPasswordChange()) LOG_WARN("Cannot clear rejected password change");
        LOG_WARN("Signal server rejected the requested password change");
      }
      next_password_attempt_ = Clock::now() + 3s;
      return;
    }

    if (action == CredentialRecoveryAction::RetryActive) {
      {
        std::lock_guard lock(password_change_mutex_);
        credential_recovery_attempt_pending_ = false;
      }
      CloseConnectionPeer();
      return;
    }

    if (!peer_ || !signal_connected_) return;
    std::string active = settings_.ActiveIdentity();
    WipeOnExit wipe{active};
    if (!ValidIdentity(active)) return;
    const auto identity = std::string_view(active);
    const bool self_hosted = config_center_->IsSelfHosted();
    const auto server = self_hosted ? config_center_->GetSignalServerHost()
                                    : config_center_->GetDefaultServerHost();
    const int port = self_hosted ? config_center_->GetSignalServerPort()
                                 : config_center_->GetDefaultSignalServerPort();
    if (action == CredentialRecoveryAction::ResumePending) {
      std::string request_id;
      auto pending = settings_.PendingPasswordChangeIdentity(self_hosted, server, port, &request_id);
      WipeOnExit wipe_pending{pending};
      if (ValidIdentity(pending) && !request_id.empty() &&
          std::string_view(pending).substr(0, 9) == identity.substr(0, 9)) {
        // The key login also returns the live password. A match resolves an
        // interrupted change without requiring an idempotent replay.
        if (pending == active) action = CredentialRecoveryAction::PromotePending;
        else {
          SubmitPasswordChange(request_id, std::string_view(pending).substr(10), true);
          return;
        }
      }
    }
    if (action == CredentialRecoveryAction::PromotePending ||
        action == CredentialRecoveryAction::ClearPending) {
      const bool stored = action == CredentialRecoveryAction::PromotePending
          ? settings_.PromotePendingPasswordChange() : settings_.ClearPendingPasswordChange();
      if (!stored) LOG_WARN("Cannot finish password recovery on disk");
      std::lock_guard lock(password_change_mutex_);
      credential_recovery_in_progress_ = credential_recovery_attempt_pending_ = false;
    }

    if (options_.password[0] == '\0' || identity.substr(10) == DesiredPassword()) {
      confirmed_ = true;
    } else {
      confirmed_ = false;
      if (Clock::now() < next_password_attempt_) return;
      next_password_attempt_ = Clock::now() + 3s;
      const auto request_id = PasswordRequestId();
      std::string pending(identity.substr(0, 10));
      pending.append(DesiredPassword());
      WipeOnExit wipe_pending{pending};
      if (settings_.StagePendingPasswordChange(pending, self_hosted, server, port, request_id))
        SubmitPasswordChange(request_id, DesiredPassword(), false);
      else LOG_WARN("Cannot stage password change on disk");
    }
  }

  const Options& options_;
  bool confirmed_ = false, status_error_ = false;
  Clock::time_point next_connect_{}, next_password_attempt_{}, next_status_check_{}, next_heartbeat_{};
  Json published_status_;
};

int RunCommand(int argc, char** argv) {
  if (argc == 2 && std::string_view(argv[1]) == "--version") {
    std::cout << CROSSDESK_VERSION << '\n';
    return 0;
  }
  if (argc == 2 && std::string_view(argv[1]) == "--help") {
    std::cout << "Usage: opl-crossdesk-host --data-dir PATH [--server HOST[:PORT]]\n"
                 "       [--server-host HOST] [--server-port PORT] [--status-file PATH]\n"
                 "       [--password PASSWORD | --password-stdin | --password-file PATH]\n"
                 "       opl-crossdesk-host --status-json --data-dir PATH [--status-file PATH] [--include-secret]\n"
                 "       opl-crossdesk-host --version | --help\n";
    return 0;
  }
  Options options;
  WipeOnExit wipe{options.password};
  ParseOptions(options, argc, argv);
  if (options.status_json) return ReadStatus(options);

  InstallSignalHandlers();
  if (options.password_stdin) ReadPassword(options, std::cin);
  if (!options.password_file.empty()) {
    std::ifstream input(options.password_file, std::ios::binary);
    ReadPassword(options, input);
    if (input.peek() != std::char_traits<char>::eof())
      throw std::invalid_argument("Password file must contain a single six-character password");
  }
#ifndef _WIN32
  umask(0077);
#endif
  private_file::EnsureDirectory(options.data_dir);
  DataDirectoryLock lock(options.data_dir / ".host.lock");
  InitLogger(Utf8(options.data_dir / "logs"), "opl-crossdesk-host");
#ifdef _WIN32
  if (!SetEnvironmentVariableW(L"OPL_CROSSDESK_HOST_DATA_DIR", options.data_dir.c_str()))
    throw std::runtime_error("Cannot set the WGC log directory");
  ScopedWinRtApartment apartment;
  if (!apartment.ready()) throw std::runtime_error("Cannot initialize Windows Runtime");
#endif
  SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
  if (!SDL_Init(SDL_INIT_EVENTS | SDL_INIT_AUDIO))
    throw std::runtime_error("Cannot initialize SDL events and audio");
  struct SdlLifetime { ~SdlLifetime() { SDL_Quit(); } } sdl;
  return HeadlessHost(options).Run();
}
}  // namespace

#ifdef _WIN32
bool GuiRuntime::SendLocalHostCommand(nlohmann::json) {
  return false;
}

bool GuiRuntime::ForwardUserSessionData(const std::string&, const std::string&,
                                        const char*, size_t, bool) {
  return false;
}
#endif
}  // namespace crossdesk

int main(int argc, char** argv) {
  try {
    return crossdesk::RunCommand(argc, argv);
  } catch (const std::exception& error) {
    std::cerr << "opl-crossdesk-host: " << error.what() << '\n';
    return 1;
  }
}
