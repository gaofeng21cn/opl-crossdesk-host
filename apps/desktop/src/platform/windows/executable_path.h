#ifndef CROSSDESK_PLATFORM_WINDOWS_EXECUTABLE_PATH_H_
#define CROSSDESK_PLATFORM_WINDOWS_EXECUTABLE_PATH_H_

#include <windows.h>

#include <filesystem>
#include <string>
#include <vector>

namespace crossdesk::platform {

// Full path of this process image, including long paths; empty on failure.
inline std::wstring CurrentExecutablePath() {
  std::vector<wchar_t> path(32768);
  const DWORD length = GetModuleFileNameW(nullptr, path.data(),
                                          static_cast<DWORD>(path.size()));
  if (length == 0 || length >= path.size()) return {};
  return {path.data(), length};
}

// A file installed next to this executable; empty if the path is unknown.
inline std::filesystem::path SiblingExecutablePath(const wchar_t* name) {
  const auto executable = CurrentExecutablePath();
  if (executable.empty()) return {};
  return std::filesystem::path(executable).parent_path() / name;
}

inline constexpr wchar_t kHeadlessHostExecutable[] = L"opl-crossdesk-host.exe";
inline constexpr wchar_t kDesktopClientExecutable[] = L"crossdesk.exe";

inline bool IsCrossDeskHostExecutable(const std::filesystem::path& filename) {
  return _wcsicmp(filename.c_str(), kHeadlessHostExecutable) == 0 ||
         _wcsicmp(filename.c_str(), kDesktopClientExecutable) == 0;
}

inline std::filesystem::path ResolveCrossDeskHost(const std::filesystem::path& directory) {
  const auto headless = directory / kHeadlessHostExecutable;
  std::error_code error;
  if (std::filesystem::is_regular_file(headless, error)) return headless;
  return directory / kDesktopClientExecutable;
}

inline std::filesystem::path ResolveCrossDeskService(const std::filesystem::path& directory) {
  const auto headless = directory / L"opl-crossdesk-service.exe";
  std::error_code error;
  if (std::filesystem::is_regular_file(headless, error)) return headless;
  return directory / L"crossdesk_service.exe";
}

}  // namespace crossdesk::platform

#endif
