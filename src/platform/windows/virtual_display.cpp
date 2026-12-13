/**
 * @file src/platform/windows/virtual_display.cpp
 * @brief SudoVDA virtual monitor creation and lifetime on Windows.
 */
#include "virtual_display.h"

// standard includes
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

// local includes
#include "src/logging.h"
#include "src/rtsp.h"
#include "src/utility.h"
#include "utf_utils.h"

// platform includes
#include <windows.h>
// MinGW setupapi.h requires the base Windows types above.
#include <setupapi.h>
#include <winioctl.h>

namespace platf::windows_virtual_display {
  using namespace std::chrono_literals;

  namespace {
    // SudoVDA 0.2 driver interface as used by Apollo v0.4.7-alpha.1.
    constexpr GUID interface_guid {0xe5bcc234, 0x1e0c, 0x418a, {0xa0, 0xd4, 0xef, 0x8b, 0x75, 0x01, 0x41, 0x4d}};
    constexpr DWORD add_display = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS);
    constexpr DWORD remove_display = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS);
    constexpr DWORD get_watchdog = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS);
    constexpr DWORD ping_driver = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x888, METHOD_BUFFERED, FILE_ANY_ACCESS);
    constexpr DWORD get_version = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x8ff, METHOD_BUFFERED, FILE_ANY_ACCESS);

    struct add_request_t {
      UINT width;  ///< Requested pixel width.
      UINT height;  ///< Requested pixel height.
      UINT refresh_millihertz;  ///< Requested refresh rate in millihertz.
      GUID id;  ///< Stable driver monitor identity.
      char name[14];  ///< EDID monitor name.
      char serial[14];  ///< EDID monitor serial.
    };

    struct target_t {
      LUID adapter;  ///< Adapter LUID assigned by the driver.
      UINT32 id;  ///< Monitor target ID on that adapter.
    };

    struct watchdog_t {
      UINT timeout;  ///< Watchdog timeout in seconds, or zero when disabled.
      UINT countdown;  ///< Time remaining before the watchdog expires.
    };

    using handle_t = util::safe_ptr_v2<void, BOOL, CloseHandle>;

    /** @brief Open an interface for the installed SudoVDA driver. */
    handle_t open_driver() {
      const auto devices = SetupDiGetClassDevsW(&interface_guid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
      if (devices == INVALID_HANDLE_VALUE) {
        return {};
      }
      auto cleanup = util::fail_guard([devices] {
        SetupDiDestroyDeviceInfoList(devices);
      });

      SP_DEVICE_INTERFACE_DATA info {};
      info.cbSize = sizeof(info);
      for (DWORD index = 0; SetupDiEnumDeviceInterfaces(devices, nullptr, &interface_guid, index, &info); ++index) {
        DWORD size {};
        SetupDiGetDeviceInterfaceDetailW(devices, &info, nullptr, 0, &size, nullptr);
        if (size < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) {
          continue;
        }
        std::vector<std::byte> storage(size);
        auto *detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W *>(storage.data());
        detail->cbSize = sizeof(*detail);
        if (!SetupDiGetDeviceInterfaceDetailW(devices, &info, detail, size, nullptr, nullptr)) {
          continue;
        }
        auto handle = CreateFileW(detail->DevicePath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle != INVALID_HANDLE_VALUE) {
          return handle_t {handle};
        }
      }
      return {};
    }

    /**
     * @brief Send a synchronous request to the driver.
     * @return True if the driver returned the expected response.
     */
    bool driver_call(HANDLE handle, DWORD code, void *input = nullptr, DWORD input_size = 0, void *output = nullptr, DWORD output_size = 0) {
      DWORD returned {};
      return DeviceIoControl(handle, code, input, input_size, output, output_size, &returned, nullptr) &&
             returned >= output_size;
    }

    /** @brief Compare two Windows display adapter identifiers. */
    bool same_adapter(const LUID &a, const LUID &b) {
      return a.LowPart == b.LowPart && a.HighPart == b.HighPart;
    }

    /** @brief Query the independent source and optionally apply a mode to that exact target. */
    std::wstring find_source(const target_t &target, DISPLAYCONFIG_SOURCE_MODE *current = nullptr, const rtsp_stream::launch_session_t *apply = nullptr) {
      UINT32 path_count {}, mode_count {};
      if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) != ERROR_SUCCESS) {
        return {};
      }
      std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
      std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
      if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count, modes.data(), nullptr) != ERROR_SUCCESS) {
        return {};
      }
      paths.resize(path_count);
      const auto path = std::ranges::find_if(paths, [&target](const auto &candidate) {
        return candidate.targetInfo.id == target.id && same_adapter(candidate.targetInfo.adapterId, target.adapter);
      });
      if (path == paths.end()) {
        return {};
      }
      // A mirrored target would expose the physical desktop through the same source.
      const auto source_count = std::ranges::count_if(paths, [&path](const auto &candidate) {
        return candidate.sourceInfo.id == path->sourceInfo.id && same_adapter(candidate.sourceInfo.adapterId, path->sourceInfo.adapterId);
      });
      if (source_count != 1) {
        return {};
      }

      if (current || apply) {
        const auto index = path->sourceInfo.modeInfoIdx;
        if (index >= mode_count || modes[index].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE || modes[index].id != path->sourceInfo.id || !same_adapter(modes[index].adapterId, path->sourceInfo.adapterId)) {
          return {};
        }
        if (current) {
          *current = modes[index].sourceMode;
        }
        if (apply) {
          // Use a fresh topology after the baseline change. Preserve all other displays and positions.
          modes[index].sourceMode.width = apply->width;
          modes[index].sourceMode.height = apply->height;
          path->targetInfo.refreshRate = {static_cast<UINT32>(apply->fps) * 1000u, 1000u};
          const auto status = SetDisplayConfig(path_count, paths.data(), mode_count, modes.data(), SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_SAVE_TO_DATABASE);
          BOOST_LOG(info) << "SudoVDA SetDisplayConfig result " << status;
        }
      }
      DISPLAYCONFIG_SOURCE_DEVICE_NAME name {};
      name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
      name.header.size = sizeof(name);
      name.header.adapterId = path->sourceInfo.adapterId;
      name.header.id = path->sourceInfo.id;
      return DisplayConfigGetDeviceInfo(&name.header) == ERROR_SUCCESS ? name.viewGdiDeviceName : L"";
    }

    /**
     * @brief Apply the requested desktop resolution and refresh to the virtual source.
     * @param target Driver-created monitor, resolved again after the baseline mode change.
     * @param source Independent Windows display source.
     * @param session Requested display mode.
     * @param change_result Receives the Windows result code if a mode change was attempted.
     * @return True once Windows reports the requested mode.
     */
    bool set_mode(const target_t &target, const std::wstring &source, const rtsp_stream::launch_session_t &session, std::optional<LONG> &change_result) {
      const auto matches = [&session](const DEVMODEW &mode) {
        return mode.dmPelsWidth == static_cast<DWORD>(session.width) &&
               mode.dmPelsHeight == static_cast<DWORD>(session.height) &&
               (mode.dmDisplayFrequency == static_cast<DWORD>(session.fps) ||
                mode.dmDisplayFrequency + 1 == static_cast<DWORD>(session.fps));
      };
      DEVMODEW mode {};
      mode.dmSize = sizeof(mode);
      if (!EnumDisplaySettingsW(source.c_str(), ENUM_CURRENT_SETTINGS, &mode)) {
        return false;
      }
      // Poll for convergence without resetting the display on every poll.
      if (change_result) {
        return matches(mode);
      }
      mode.dmPelsWidth = session.width;
      mode.dmPelsHeight = session.height;
      mode.dmDisplayFrequency = session.fps;
      mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY;
      change_result = ChangeDisplaySettingsExW(source.c_str(), &mode, nullptr, CDS_UPDATEREGISTRY, nullptr);
      BOOST_LOG(info) << "SudoVDA baseline " << session.fps << " Hz result " << *change_result;
      if (*change_result != DISP_CHANGE_SUCCESSFUL && session.fps > 1 && find_source(target) == source) {
        mode.dmDisplayFrequency = session.fps - 1;
        change_result = ChangeDisplaySettingsExW(source.c_str(), &mode, nullptr, CDS_UPDATEREGISTRY, nullptr);
        BOOST_LOG(info) << "SudoVDA alternate " << session.fps - 1 << " Hz result " << *change_result;
      }
      return find_source(target, nullptr, &session) == source &&
             EnumDisplaySettingsW(source.c_str(), ENUM_CURRENT_SETTINGS, &mode) && matches(mode);
    }

    /** @brief Own one installed-driver monitor and keep its watchdog alive. */
    class sudo_display_t final: public display_t {
    public:
      sudo_display_t(handle_t handle, GUID id, target_t target):
          handle_ {std::move(handle)},
          id_ {id},
          target_ {target} {}

      ~sudo_display_t() override {
        if (watchdog_.joinable()) {
          watchdog_.request_stop();
          watchdog_.join();
        }
        if (!driver_call(handle_.get(), remove_display, &id_, sizeof(id_))) {
          BOOST_LOG(warning) << "Could not remove the owned SudoVDA virtual display";
        }
      }

      std::string name() const override {
        return utf_utils::to_utf8(find_source(target_));
      }

      /** @brief Keep the driver watchdog alive until this monitor is removed. */
      void start_watchdog(UINT timeout) {
        if (timeout == 0) {
          return;
        }
        watchdog_ = std::jthread([this, interval = std::chrono::seconds(timeout) / 3 + 100ms](std::stop_token stop) {
          std::condition_variable_any wake;
          std::mutex mutex;
          std::unique_lock lock {mutex};
          while (!stop.stop_requested()) {
            if (!driver_call(handle_.get(), ping_driver)) {
              BOOST_LOG(warning) << "Could not refresh the SudoVDA watchdog";
            }
            wake.wait_for(lock, stop, interval, [] {
              return false;
            });
          }
        });
      }

    private:
      handle_t handle_;  ///< SudoVDA device connection.
      GUID id_;  ///< Monitor identity used to remove the exact owned display.
      target_t target_;  ///< Driver-assigned target used to resolve the capture source.
      std::jthread watchdog_;  ///< Driver keep-alive worker.
    };
  }  // namespace

  crypto::sha256_t client_identity(std::string_view certificate) {
    return crypto::hash("sunshine-windows-virtual-display:" + std::string {certificate});
  }

  crypto::sha256_t mode_identity(const rtsp_stream::launch_session_t &session) {
    return crypto::hash("sunshine-windows-virtual-mode:" + std::to_string(session.width) + "x" + std::to_string(session.height) + "@" + std::to_string(session.fps) + ":" + session.client_cert);
  }

  std::unique_ptr<display_t> create(const rtsp_stream::launch_session_t &session) {
    if (session.client_cert.empty()) {
      BOOST_LOG(error) << "A paired client identity is required to create a Windows virtual display";
      return nullptr;
    }
    add_request_t request {
      static_cast<UINT>(session.width),
      static_cast<UINT>(session.height),
      static_cast<UINT>(session.fps * 1000),
      {},
      "Sunshine",
      {}
    };
    constexpr int max_attempts = 2;
    for (int attempt = 1; attempt <= max_attempts; ++attempt) {
      // Keep working desktop layouts. On retry, avoid reloading the same cached monitor settings.
      const auto identity = attempt == 1 ? client_identity(session.client_cert) : mode_identity(session);
      std::memcpy(&request.id, identity.data(), sizeof(request.id));
      constexpr char hex[] = "0123456789ABCDEF";
      for (size_t i = 0; i < sizeof(request.serial) - 1; ++i) {
        const auto byte = identity[i / 2];
        request.serial[i] = hex[i % 2 == 0 ? byte >> 4 : byte & 0xf];
      }
      auto handle = open_driver();
      std::array<std::uint8_t, 4> version {};
      watchdog_t watchdog {};
      if (!handle || !driver_call(handle.get(), get_version, nullptr, 0, version.data(), version.size()) || version[0] != 0 || version[1] < 2 || !driver_call(handle.get(), get_watchdog, nullptr, 0, &watchdog, sizeof(watchdog))) {
        BOOST_LOG(error) << "Cannot use SudoVDA. Install a compatible 0.2 driver and verify the display adapter is enabled";
        return nullptr;
      }

      // The watchdog also clears an orphan following termination of the host process.
      if (watchdog.timeout != 0 && !driver_call(handle.get(), ping_driver)) {
        BOOST_LOG(error) << "Could not start the SudoVDA watchdog";
        return nullptr;
      }
      target_t target {};
      if (!driver_call(handle.get(), add_display, &request, sizeof(request), &target, sizeof(target))) {
        BOOST_LOG(error) << "SudoVDA could not add the requested virtual monitor";
        return nullptr;
      }

      auto display = std::make_unique<sudo_display_t>(std::move(handle), request.id, target);
      display->start_watchdog(watchdog.timeout);
      std::optional<LONG> change_result;
      const auto deadline = std::chrono::steady_clock::now() + 2500ms;
      do {
        if (auto source = find_source(target); !source.empty() && set_mode(target, source, session, change_result)) {
          BOOST_LOG(info) << "Prepared Windows virtual display " << utf_utils::to_utf8(source) << " at "
                          << session.width << 'x' << session.height << '@' << session.fps << " Hz";
          return display;
        }
        std::this_thread::sleep_for(100ms);
      } while (std::chrono::steady_clock::now() < deadline);

      const auto outcome = change_result ? "Windows mode change result " + std::to_string(*change_result) : "independent display source unavailable";
      BOOST_LOG(warning) << "SudoVDA attempt " << attempt << '/' << max_attempts << " timed out at "
                         << session.width << 'x' << session.height << '@' << session.fps << " Hz: " << outcome;
      // Re-query the actual owned target. Never use the default desktop or a cloned path.
      DISPLAYCONFIG_SOURCE_MODE current {};
      const auto source = find_source(target, &current);
      if (can_scale_virtual_source(!source.empty(), current.width, current.height, attempt == max_attempts)) {
        BOOST_LOG(warning) << "Using independent virtual display " << utf_utils::to_utf8(source)
                           << " at " << current.width << 'x' << current.height << " with stream scaling";
        return display;
      }
      // Remove the failed monitor before asking Windows to attach a new one.
      display.reset();
      if (attempt < max_attempts) {
        std::this_thread::sleep_for(250ms);
      }
    }
    BOOST_LOG(error) << "SudoVDA did not expose an independent display at the requested client mode after retrying";
    return nullptr;
  }
}  // namespace platf::windows_virtual_display
