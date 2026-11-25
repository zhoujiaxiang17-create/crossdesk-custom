#include "runtime/gui_runtime.h"

#include <SDL3/SDL_timer.h>

#include <algorithm>
#include <chrono>

#include "rd_log.h"

#ifdef _WIN32
#include "interactive_desktop.h"
#include "platform/windows/screen_capturer/display_resolution_win.h"
#elif defined(__APPLE__)
#include "platform/macos/screen_capturer/display_resolution_mac.h"
#elif defined(__linux__) && !defined(__OHOS__)
#include "platform/linux/screen_capturer/display_resolution_linux.h"
#endif

namespace crossdesk {
namespace {
// Serialize native queries/restoration with mode changes on the worker thread.
std::mutex native_display_resolution_mutex;
constexpr const char *kCustomVddRestoreKey = "!crossdesk_custom_vdd";
constexpr uint64_t kResolutionSwitchCooldownMs = 400;
constexpr Uint32 kCustomVddSettleMs = 150;

void InjectClientDisplayResolution(std::vector<DisplayResolutionInfo> &displays,
                                   const DisplayResolution &client_resolution) {
  if (!ValidDisplayResolution(client_resolution))
    return;
  const DisplayResolution normalized{client_resolution.width & ~1,
                                     client_resolution.height & ~1};
  if (normalized.width < 640 || normalized.height < 480 ||
      normalized.width > 8192 || normalized.height > 8192)
    return;
  for (auto &info : displays) {
    if (!info.supports_custom_resolution)
      continue;
    if (std::find(info.modes.begin(), info.modes.end(), normalized) !=
        info.modes.end())
      continue;
    if (info.modes.size() >= kMaxDisplayResolutionModes)
      info.modes.pop_back();
    info.modes.insert(info.modes.begin(), normalized);
  }
}
} // namespace

std::vector<DisplayResolutionInfo>
GuiRuntime::BuildCachedDisplayResolutionsLocked() const {
#ifdef _WIN32
  return QueryWindowsDisplayResolutions(devices_.display_info_list(),
                                        devices_.CanProvisionCustomVirtualDisplay(),
                                        {});
#elif defined(__APPLE__)
  return QueryMacDisplayResolutions(devices_.display_info_list());
#elif defined(__linux__) && !defined(__OHOS__)
  return QueryLinuxDisplayResolutions(devices_.display_info_list());
#else
  return {};
#endif
}

DisplayResolution GuiRuntime::LatestClientDisplayResolution() const {
  std::lock_guard lock(display_resolution_commands_mutex_);
  for (const auto &[id, resolution] : client_display_resolutions_) {
    if (ValidDisplayResolution(resolution))
      return resolution;
  }
  return {};
}

std::vector<DisplayResolutionInfo> GuiRuntime::QueryHostDisplayResolutions() {
  std::vector<DisplayResolutionInfo> result;
  {
    std::lock_guard lock(cached_display_resolutions_mutex_);
    if (!cached_display_resolutions_.empty())
      result = cached_display_resolutions_;
  }
  if (result.empty()) {
    std::lock_guard native_lock(native_display_resolution_mutex);
    result = BuildCachedDisplayResolutionsLocked();
    if (!result.empty()) {
      std::lock_guard cache_lock(cached_display_resolutions_mutex_);
      cached_display_resolutions_ = result;
    }
  }
  InjectClientDisplayResolution(result, LatestClientDisplayResolution());
  return result;
}

void GuiRuntime::StartDisplayResolutionWorker() {
  if (display_resolution_worker_started_ || display_resolution_worker_stop_)
    return;
  display_resolution_worker_started_ = true;
  display_resolution_worker_ =
      std::thread(&GuiRuntime::DisplayResolutionWorkerLoop, this);
}

void GuiRuntime::StopDisplayResolutionWorker() {
  std::thread worker;
  {
    std::lock_guard lock(display_resolution_commands_mutex_);
    display_resolution_worker_stop_ = true;
    display_resolution_work_pending_ = true;
    if (display_resolution_worker_.joinable())
      worker = std::move(display_resolution_worker_);
    display_resolution_worker_started_ = false;
  }
  display_resolution_cv_.notify_all();
  if (worker.joinable())
    worker.join();
}

void GuiRuntime::QueueDisplayResolutionChange(
    const std::string &id, PeerEventHandler *source,
    const DisplayResolutionChange &change) {
  const auto epoch = display_resolution_epoch_.load();
  const auto events = ControllerEvents(id);
  if (events.get() != source || !IsAuthorizedController(id))
    return;
  {
    std::lock_guard lock(display_resolution_commands_mutex_);
    StartDisplayResolutionWorker();
    // Coalesce pending requests for the same target display (latest wins).
    display_resolution_commands_.erase(
        std::remove_if(display_resolution_commands_.begin(),
                       display_resolution_commands_.end(),
                       [&](const PendingDisplayResolution &item) {
                         return item.remote_id == id &&
                                item.change.display_id == change.display_id;
                       }),
        display_resolution_commands_.end());
    if (display_resolution_commands_.size() >= 32)
      display_resolution_commands_.pop_front();
    display_resolution_commands_.push_back({id, events, change, epoch});
    display_resolution_work_pending_ = true;
  }
  display_resolution_cv_.notify_one();
}

void GuiRuntime::BeginDisplayResolutionStartup(const std::string &id,
                                               PeerEventHandler *source) {
  const auto events = ControllerEvents(id);
  if (events.get() != source) return;
  {
    std::lock_guard lock(display_resolution_commands_mutex_);
    StartDisplayResolutionWorker();
    auto &initial = initial_display_resolutions_[id];
    if (initial.source.lock() != events) initial = {};
    initial.source = events;
    if (!initial.state.connected)
      initial.generation = ++next_display_resolution_startup_;
    initial.state.Begin(SDL_GetTicks());
    display_resolution_work_pending_ = true;
  }
  display_resolution_cv_.notify_one();
}

void GuiRuntime::ReceiveDisplayResolutionStartup(
    const std::string &id, PeerEventHandler *source,
    std::vector<DisplayResolutionPreference> preferences) {
  const auto events = ControllerEvents(id);
  if (events.get() != source) return;
  {
    std::lock_guard lock(display_resolution_commands_mutex_);
    StartDisplayResolutionWorker();
    auto &initial = initial_display_resolutions_[id];
    if (initial.source.lock() != events) initial = {};
    initial.source = events;
    initial.state.Receive(std::move(preferences));
    display_resolution_work_pending_ = true;
  }
  display_resolution_cv_.notify_one();
}

void GuiRuntime::ReceiveClientDisplayResolution(
    const std::string &id, PeerEventHandler *source,
    const DisplayResolution &resolution) {
  const auto events = ControllerEvents(id);
  if (events.get() != source || !IsAuthorizedController(id) ||
      !ValidDisplayResolution(resolution))
    return;
  const DisplayResolution normalized{resolution.width & ~1,
                                     resolution.height & ~1};
  {
    std::lock_guard lock(display_resolution_commands_mutex_);
    StartDisplayResolutionWorker();
    client_display_resolutions_[id] = normalized;
    pending_client_capability_announce_id_ = id;
    display_resolution_work_pending_ = true;
  }
  display_resolution_cv_.notify_one();
}

bool GuiRuntime::DisplayResolutionsReadyForCapture(const std::string &id) {
  std::lock_guard lock(display_resolution_commands_mutex_);
  const auto now = SDL_GetTicks();
  if (!id.empty()) {
    const auto found = initial_display_resolutions_.find(id);
    return found == initial_display_resolutions_.end() ||
           found->second.state.Ready(now);
  }
  return std::all_of(initial_display_resolutions_.begin(),
                     initial_display_resolutions_.end(),
                     [&](const auto &entry) {
                       return entry.second.state.Ready(now);
                     });
}

bool GuiRuntime::ApplyHostDisplayResolution(
    const DisplayResolutionChange &change) {
  const auto now = SDL_GetTicks();
  if (last_display_resolution_apply_tick_ != 0 &&
      now - last_display_resolution_apply_tick_ < kResolutionSwitchCooldownMs) {
    SDL_Delay(static_cast<Uint32>(
        kResolutionSwitchCooldownMs -
        (now - last_display_resolution_apply_tick_)));
  }
  last_display_resolution_apply_tick_ = SDL_GetTicks();

  devices_.NotifyDisplayResolutionTransition(3000);

  std::vector<DisplayResolutionInfo> native_available;
  {
    std::lock_guard lock(native_display_resolution_mutex);
    native_available = BuildCachedDisplayResolutionsLocked();
    {
      std::lock_guard cache_lock(cached_display_resolutions_mutex_);
      cached_display_resolutions_ = native_available;
    }
  }
  auto available = native_available;
  InjectClientDisplayResolution(available, LatestClientDisplayResolution());

  const auto selected = std::find_if(
      available.begin(), available.end(), [&](const auto &info) {
        return SupportsDisplayResolution(info, change) ||
               (change.custom && SupportsCustomDisplayResolution(info, change));
      });
  // Unsupported or stale requests must never create a restoration record.
  if (selected == available.end())
    return false;

  const auto native_match = std::find_if(
      native_available.begin(), native_available.end(),
      [&](const auto &info) { return SupportsDisplayResolution(info, change); });

#ifdef _WIN32
  const bool native_supported = native_match != native_available.end();
  if (native_supported) {
    if (devices_.IsCustomVirtualDisplayActive() &&
        display_resolution_restoration_.Contains(kCustomVddRestoreKey)) {
      std::lock_guard lock(native_display_resolution_mutex);
      if (!IsCurrentSessionUserDesktopActive())
        return false;
      display_resolution_restoration_.RestoreOne(kCustomVddRestoreKey);
      SDL_Delay(kCustomVddSettleMs);
      devices_.ForceSyncDisplayInfo();
      devices_.RequestCaptureTopologyRefresh();
      native_available = BuildCachedDisplayResolutionsLocked();
      {
        std::lock_guard cache_lock(cached_display_resolutions_mutex_);
        cached_display_resolutions_ = native_available;
      }
    } else if (selected->current == change.resolution) {
      return true;
    }
    const auto displays = devices_.display_info_list();
    std::lock_guard lock(native_display_resolution_mutex);
    if (!IsCurrentSessionUserDesktopActive())
      return false;
    const bool ok = display_resolution_restoration_.Apply(
        change.display_key,
        [&] { return CaptureWindowsDisplayResolution(displays, change); },
        [&] { return ApplyWindowsDisplayResolution(displays, change); });
    if (ok) {
      devices_.ForceSyncDisplayInfo();
      devices_.RequestCaptureTopologyRefresh();
      auto updated = BuildCachedDisplayResolutionsLocked();
      std::lock_guard cache_lock(cached_display_resolutions_mutex_);
      cached_display_resolutions_ = std::move(updated);
    }
    return ok;
  }

  // Option A: activate CrossDesk's usbmmidd virtual display at exact resolution.
  if (!SupportsCustomDisplayResolution(*selected, change) ||
      !devices_.CanProvisionCustomVirtualDisplay()) {
    return false;
  }
  if (devices_.IsCustomVirtualDisplayActive() &&
      selected->current == change.resolution) {
    return true;
  }
  std::lock_guard lock(native_display_resolution_mutex);
  if (!IsCurrentSessionUserDesktopActive())
    return false;
  const bool ok = display_resolution_restoration_.Apply(
      kCustomVddRestoreKey,
      [this]() -> DisplayResolutionRestoration::Restore {
        return [this] {
          devices_.NotifyDisplayResolutionTransition(3000);
          devices_.ReleaseCustomResolutionVirtualDisplay();
          devices_.ForceSyncDisplayInfo();
          devices_.RequestCaptureTopologyRefresh();
          return true;
        };
      },
      [&] {
        std::string error;
        if (!devices_.ActivateCustomResolutionVirtualDisplay(
                change.resolution.width, change.resolution.height, 9, &error)) {
          LOG_WARN("Custom virtual display switch failed ({}x{}): {}",
                   change.resolution.width, change.resolution.height, error);
          return false;
        }
        devices_.ForceSyncDisplayInfo();
        devices_.RequestCaptureTopologyRefresh();
        SDL_Delay(kCustomVddSettleMs);
        devices_.ForceSyncDisplayInfo();
        return true;
      });
  if (ok) {
    auto updated = BuildCachedDisplayResolutionsLocked();
    std::lock_guard cache_lock(cached_display_resolutions_mutex_);
    cached_display_resolutions_ = std::move(updated);
  }
  return ok;
#elif defined(__APPLE__)
  if (selected->current == change.resolution)
    return true;
  const auto displays = devices_.display_info_list();
  std::lock_guard lock(native_display_resolution_mutex);
  return display_resolution_restoration_.Apply(
      change.display_key,
      [&] { return CaptureMacDisplayResolution(displays, change); },
      [&] { return ApplyMacDisplayResolution(displays, change); });
#elif defined(__linux__) && !defined(__OHOS__)
  if (selected->current == change.resolution)
    return true;
  const auto displays = devices_.display_info_list();
  std::lock_guard lock(native_display_resolution_mutex);
  return display_resolution_restoration_.Apply(
      change.display_key,
      [&] { return CaptureLinuxDisplayResolution(displays, change); },
      [&] { return ApplyLinuxDisplayResolution(displays, change); });
#else
  (void)native_match;
  return false;
#endif
}

void GuiRuntime::RestoreHostDisplayResolutions(bool force) {
  const auto epoch = display_resolution_epoch_.load();
  const bool disconnected = epoch != handled_display_resolution_epoch_;
  handled_display_resolution_epoch_ = epoch;
  if (display_resolution_restoration_.Empty())
    return;
  const auto now = SDL_GetTicks();
  // A disconnect boundary must survive a rapid reconnect. Otherwise retry
  // failed restoration only while idle, without disrupting an active session.
  if (!disconnected && !force &&
      (now < next_display_resolution_restore_ ||
       !ConnectedControllers().empty()))
    return;
  next_display_resolution_restore_ = now + 2000;
  devices_.NotifyDisplayResolutionTransition(3000);
  std::lock_guard lock(native_display_resolution_mutex);
#ifdef _WIN32
  if (!IsCurrentSessionUserDesktopActive())
    return;
#endif
  if (display_resolution_restoration_.RestoreAll())
    LOG_INFO("Restored original display modes after remote control");
  else if (disconnected || force)
    LOG_WARN("Could not restore every display mode; will retry while idle");
  devices_.ForceSyncDisplayInfo();
  devices_.RequestCaptureTopologyRefresh();
  auto updated = BuildCachedDisplayResolutionsLocked();
  {
    std::lock_guard cache_lock(cached_display_resolutions_mutex_);
    cached_display_resolutions_ = std::move(updated);
  }
  next_display_resolution_poll_ = 0;
}

void GuiRuntime::ProcessDisplayResolutionWorkerStep() {
  RestoreHostDisplayResolutions();

  std::string announce_id;
  std::vector<std::pair<std::string, InitialDisplayResolutions>> initial;
  {
    std::lock_guard lock(display_resolution_commands_mutex_);
    announce_id.swap(pending_client_capability_announce_id_);
    for (auto &[id, startup] : initial_display_resolutions_) {
      if (!startup.state.NeedsApply())
        continue;
      initial.emplace_back(id, startup);
    }
  }
  if (!announce_id.empty() && !stopping_ && IsAuthorizedController(announce_id)) {
    {
      std::lock_guard lock(native_display_resolution_mutex);
      auto updated = BuildCachedDisplayResolutionsLocked();
      std::lock_guard cache_lock(cached_display_resolutions_mutex_);
      cached_display_resolutions_ = std::move(updated);
    }
    AnnounceHostCapabilities(announce_id);
  }

  for (const auto &[id, startup] : initial) {
    const auto source = startup.source.lock();
    const auto active = [&] {
      if (stopping_ || !source || !source->IsActive() ||
          source != ControllerEvents(id) || !IsAuthorizedController(id))
        return false;
      std::lock_guard lock(display_resolution_commands_mutex_);
      const auto found = initial_display_resolutions_.find(id);
      return found != initial_display_resolutions_.end() &&
             found->second.generation == startup.generation &&
             found->second.source.lock() == source;
    };
    if (!active())
      continue;
    for (const auto &preference : startup.state.preferences) {
      RestoreHostDisplayResolutions();
      if (!active())
        break;
      const auto available = QueryHostDisplayResolutions();
      const auto display = std::find_if(
          available.begin(), available.end(), [&](const auto &info) {
            return info.display_key == preference.display_key;
          });
      if (display == available.end())
        continue;
      const DisplayResolutionChange change{display->display_id,
                                           display->display_key,
                                           preference.resolution};
      if (!ApplyHostDisplayResolution(change))
        LOG_INFO("Remembered display resolution is unavailable; keeping current mode");
    }
    RestoreHostDisplayResolutions();
    {
      std::lock_guard lock(display_resolution_commands_mutex_);
      const auto found = initial_display_resolutions_.find(id);
      if (found != initial_display_resolutions_.end() &&
          found->second.source.lock() == source &&
          found->second.generation == startup.generation) {
        found->second.state.applied = true;
        found->second.state.preferences.clear();
      }
    }
    if (active() && !startup.state.preferences.empty())
      AnnounceHostCapabilities(id);
  }

  std::deque<PendingDisplayResolution> commands;
  {
    std::lock_guard lock(display_resolution_commands_mutex_);
    commands.swap(display_resolution_commands_);
  }
  for (const auto &command : commands) {
    RestoreHostDisplayResolutions();
    const auto source = command.source.lock();
    if (stopping_ || command.epoch != display_resolution_epoch_.load() ||
        !source || !source->IsActive() ||
        source != ControllerEvents(command.remote_id) ||
        !IsAuthorizedController(command.remote_id))
      continue;
    RemoteAction reply;
    reply.type = ControlType::display_resolution_status;
    reply.resolution_change = command.change;
    reply.resolution_change.accepted =
        ApplyHostDisplayResolution(command.change);
    reply.display_resolutions = QueryHostDisplayResolutions();
    const auto message = reply.to_json();
    SendControllerData(command.remote_id, message.data(), message.size(),
                       control_data_label_.c_str());
    next_display_resolution_poll_ = 0;
  }

  RestoreHostDisplayResolutions();
  const auto now = SDL_GetTicks();
  if (now < next_display_resolution_poll_)
    return;
  next_display_resolution_poll_ = now + 2000;
  const auto controllers = ConnectedControllers();
  if (controllers.empty())
    return;
  std::vector<DisplayResolutionInfo> native_current;
  {
    std::lock_guard lock(native_display_resolution_mutex);
    native_current = BuildCachedDisplayResolutionsLocked();
    {
      std::lock_guard cache_lock(cached_display_resolutions_mutex_);
      cached_display_resolutions_ = native_current;
    }
  }
  InjectClientDisplayResolution(native_current,
                                LatestClientDisplayResolution());
  if (native_current == last_display_resolutions_)
    return;
  last_display_resolutions_ = std::move(native_current);
  const auto message = BuildHostInformation();
  for (const auto &id : controllers) {
    if (IsAuthorizedController(id))
      SendControllerData(id, message.data(), message.size(),
                         control_data_label_.c_str());
  }
}

void GuiRuntime::DisplayResolutionWorkerLoop() {
  while (true) {
    {
      std::unique_lock lock(display_resolution_commands_mutex_);
      display_resolution_cv_.wait_for(
          lock, std::chrono::milliseconds(500), [&] {
            return display_resolution_worker_stop_ ||
                   display_resolution_work_pending_ ||
                   !display_resolution_commands_.empty();
          });
      if (display_resolution_worker_stop_)
        break;
      display_resolution_work_pending_ = false;
    }
    ProcessDisplayResolutionWorkerStep();
  }
}

void GuiRuntime::HandleDisplayResolutionChanges() {
  bool wake = false;
  {
    std::lock_guard lock(display_resolution_commands_mutex_);
    StartDisplayResolutionWorker();
    if (display_resolution_epoch_.load() != handled_display_resolution_epoch_ ||
        !display_resolution_commands_.empty()) {
      display_resolution_work_pending_ = true;
      wake = true;
    }
  }
  if (wake)
    display_resolution_cv_.notify_one();
}

} // namespace crossdesk
