#pragma once

#include <kodi/addon-instance/PVR.h>
#include "Models.h"
#include "ProviderManager.h"
#include "ChannelManager.h"
#include "EPGManager.h"
#include "RecordingManager.h"
#include "TimerManager.h"
#include <memory>
#include <atomic>
#include <mutex>
#include <thread>
#include <condition_variable>

// Forward declare nlohmann types to avoid a heavier include in the header
#include <nlohmann/json.hpp>

class ATTR_DLL_LOCAL CPVRUltimate : public kodi::addon::CAddonBase,
                                     public kodi::addon::CInstancePVRClient {
public:
  CPVRUltimate();
  ~CPVRUltimate() override;

  ADDON_STATUS SetSetting(const std::string& settingName,
                         const kodi::addon::CSettingValue& settingValue) override;

  PVR_ERROR GetCapabilities(kodi::addon::PVRCapabilities& capabilities) override;
  PVR_ERROR GetBackendName(std::string& name) override;
  PVR_ERROR GetBackendVersion(std::string& version) override;
  PVR_ERROR GetConnectionString(std::string& connection) override;
  PVR_ERROR GetDriveSpace(uint64_t& total, uint64_t& used) override;

  PVR_ERROR GetProvidersAmount(int& amount) override;
  PVR_ERROR GetProviders(kodi::addon::PVRProvidersResultSet& results) override;

    PVR_ERROR GetChannelsAmount(int& amount) override;
    PVR_ERROR GetChannels(bool bRadio, kodi::addon::PVRChannelsResultSet& results) override;
#ifdef ULTIMATE_HAS_PVR_SOURCE
    PVR_ERROR GetChannelStreamProperties(
        const kodi::addon::PVRChannel& channel,
        PVR_SOURCE source,
        std::vector<kodi::addon::PVRStreamProperty>& properties) override;
#else
    PVR_ERROR GetChannelStreamProperties(
        const kodi::addon::PVRChannel& channel,
        std::vector<kodi::addon::PVRStreamProperty>& properties) override;
#endif

  PVR_ERROR GetChannelGroupsAmount(int& amount) override;
  PVR_ERROR GetChannelGroups(bool bRadio, kodi::addon::PVRChannelGroupsResultSet& results) override;
  PVR_ERROR GetChannelGroupMembers(const kodi::addon::PVRChannelGroup& group,
                                  kodi::addon::PVRChannelGroupMembersResultSet& results) override;

  PVR_ERROR GetSignalStatus(int channelUid, kodi::addon::PVRSignalStatus& signalStatus) override;

  PVR_ERROR GetEPGForChannel(int channelUid, time_t start, time_t end,
                            kodi::addon::PVREPGTagsResultSet& results) override;
  PVR_ERROR IsEPGTagRecordable(const kodi::addon::PVREPGTag& tag, bool& bIsRecordable) override;
  PVR_ERROR IsEPGTagPlayable(const kodi::addon::PVREPGTag& tag, bool& bIsPlayable) override;
  PVR_ERROR GetEPGTagStreamProperties(const kodi::addon::PVREPGTag& tag,
                                     std::vector<kodi::addon::PVRStreamProperty>& properties) override;

  PVR_ERROR GetRecordingsAmount(bool deleted, int& amount) override;
  PVR_ERROR GetRecordings(bool deleted, kodi::addon::PVRRecordingsResultSet& results) override;
  PVR_ERROR DeleteRecording(const kodi::addon::PVRRecording& recording) override;
  PVR_ERROR GetRecordingStreamProperties(
      const kodi::addon::PVRRecording& recording,
      std::vector<kodi::addon::PVRStreamProperty>& properties) override;
  PVR_ERROR GetRecordingEdl(const kodi::addon::PVRRecording& recording,
                           std::vector<kodi::addon::PVREDLEntry>& edl) override;

  PVR_ERROR GetTimerTypes(std::vector<kodi::addon::PVRTimerType>& types) override;
  PVR_ERROR GetTimersAmount(int& amount) override;
  PVR_ERROR GetTimers(kodi::addon::PVRTimersResultSet& results) override;
  PVR_ERROR AddTimer(const kodi::addon::PVRTimer& timer) override;
  PVR_ERROR DeleteTimer(const kodi::addon::PVRTimer& timer, bool forceDelete) override;
  PVR_ERROR UpdateTimer(const kodi::addon::PVRTimer& timer) override;

  PVR_ERROR OnSystemWake() override;

  // Provider selection dialog, opened from the addon settings (settings hook).
  PVR_ERROR CallSettingsMenuHook(const kodi::addon::PVRMenuhook& menuhook) override;

private:
  // Configuration
  std::string m_backendUrl;
  int m_backendPort;
  std::string m_apiKey;         // sent as "Authorization: Bearer <key>" - restored, was dropped
                                 // entirely in the rapidjson migration (no member, no SetSetting
                                 // handling, no header ever sent).
  std::string m_customHeaders;  // raw "|"-joined extra header string, restored for the same reason.
  std::mutex m_configMutex;

  std::atomic<bool> m_backendAvailable;
  std::atomic<int> m_maxRetries;
  std::atomic<int> m_retryDelayMs;
  std::atomic<bool> m_supportsPiggyback;
  std::atomic<bool> m_useModernDrm;
  std::atomic<bool> m_isaAvailable{true};   // inputstream.adaptive installed AND enabled
  std::atomic<bool> m_providerDialogOpen{false};

  // EPG mode: Off (no EPG) / Backend / External (external service, falls back to backend).
  // m_epgServiceUrl is guarded by m_configMutex, same as m_backendUrl.
  std::atomic<EPGManager::EpgMode> m_epgMode{EPGManager::EpgMode::Backend};
  std::string m_epgServiceUrl;

  static EPGManager::EpgMode ClampEpgMode(int value) {
    if (value <= 0) return EPGManager::EpgMode::Off;
    if (value >= 2) return EPGManager::EpgMode::External;
    return EPGManager::EpgMode::Backend;
  }

  // Background initialization. Backend discovery + all initial data loads run
  // on m_initThread so a slow/unreachable backend cannot block Kodi's PVR
  // client construction (which has its own watchdog timeout and can mark the
  // addon broken if Create() doesn't return promptly). m_initialized gates
  // every public accessor below until the first load completes; the
  // destructor signals m_stopInit and joins the thread so no callback fires
  // into a partially-destroyed object.
  std::thread m_initThread;
  std::thread m_uiThread;  // runs the provider selection dialog off the GUI thread
  std::atomic<bool> m_stopInit{false};
  std::atomic<bool> m_initRunning{false};
  std::atomic<bool> m_initialized{false};
  std::condition_variable m_initCv;
  std::mutex m_initMutex;

  void InitializeAsync();
  void EnsureInitThreadStopped();
  bool IsReady() const { return m_initialized.load() && m_backendAvailable.load(); }

  // Managers
  std::unique_ptr<ProviderManager> m_providerManager;
  std::unique_ptr<ChannelManager> m_channelManager;
  std::unique_ptr<EPGManager> m_epgManager;
  std::unique_ptr<RecordingManager> m_recordingManager;
  std::unique_ptr<TimerManager> m_timerManager;

  // HTTP methods
  std::string HttpGet(const std::string& url);

  bool HttpGetWithHeaders(const std::string& url,
                          std::string& response,
                          std::string& drmConfigsBase64,
                          std::string& streamHeadersBase64);

  bool HttpDelete(const std::string& url);

  bool HttpPost(const std::string& url, const std::string& body);

  bool HttpPut(const std::string& url, const std::string& body);
  // opened (optional): set to true once the request was accepted (HTTP success), even if the
  // body is empty - lets callers tell "204 No Content" from a failed request.
  std::string HttpSendRequest(const std::string& url, const std::string& method, const std::string& body,
                              bool* opened = nullptr);

  // Core methods
  bool RetryBackendCall(const std::string& operationName);

  static void SleepMs(int milliseconds);
  // NEW: sleep in 200 ms steps, returns false if a stop was requested.
  bool SleepInterruptible(int ms);
  // NEW: bounded wait while any enabled provider is in state "warming".
  void WaitForBackendWarmup(const std::function<std::string(const std::string&)>& httpGet,
                            const std::function<bool(const std::string&, nlohmann::json&)>& parseJson,
                            int timeoutMs);
  // NEW: retries failed providers with growing delays; never drops channels.
  void RetryIncompleteChannels(std::vector<std::string> failed);
  // Blocks until the provider list could be loaded; false if stopped before that.
  bool WaitForBackend(const std::function<bool(const std::string&, nlohmann::json&)>& parseJson);

  void DetectInputstreamVersion();

  // Provider selection (client-side only; the backend is never modified)
  void ShowProviderSelection();
  void ReloadAfterProviderChange();
  // First start (no selection file yet): ask which providers to use BEFORE any
  // channel/warm-up work. Cancel = all providers + remember; idle timeout = all
  // providers, ask again next start.
  void MaybeRunFirstStartSelection(const std::function<std::string(const std::string&)>& httpGet,
                                   const std::function<bool(const std::string&, nlohmann::json&)>& parseJson);
  void WaitForGuiReady(int maxMs);

  // Single attempt, no retry/backoff. For optional lookups where a 404 is a valid
  // answer (e.g. /drm of a clear stream) - HttpGet would burn maxRetries*retryDelay on it.
  std::string HttpGetNoRetry(const std::string& url);
  void DetectBackendCapabilities();
  std::string BuildApiUrl(const std::string& endpoint);

  // DRM methods
  DRMConfig GetDRMConfig(const std::string& provider, const std::string& channelId,
                        bool isRecording = false);
  nlohmann::json GetDRMConfigJson(const std::string& provider, const std::string& channelId,
                                       bool isRecording = false);
  std::string GetManifestUrl(const std::string& provider, const std::string& channelId);
  void ApplyDRMProperties(std::vector<kodi::addon::PVRStreamProperty>& properties,
                          const std::string& provider, const std::string& channelId,
                          bool useCdm, const std::string& drmConfigsBase64,
                          bool isRecording = false);

  // Decodes streamHeadersBase64 (the "stream_headers_base64" field from a manifest response)
  // and applies inputstream.adaptive.manifest_headers / .stream_headers properties. Shared by
  // the live channel path and the EPG catchup path so header-parsing logic exists in one place.
  static void ApplyStreamHeaders(std::vector<kodi::addon::PVRStreamProperty>& properties,
                                 const std::string& streamHeadersBase64);
};