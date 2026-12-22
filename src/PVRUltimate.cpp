#include "PVRUltimate.h"
#include "Utils.h"
#include "ProviderSelectDialog.h"
#include <kodi/General.h>
#include <kodi/AddonBase.h>
#include <kodi/Filesystem.h>
#include <kodi/gui/General.h>
#include <sstream>
#include <ctime>
#include <algorithm>
#include <thread>
#include <chrono>
#include <atomic>

CPVRUltimate::CPVRUltimate()
    : m_backendUrl("127.0.0.1"),
      m_backendPort(7777),
      m_backendAvailable(false),
      m_maxRetries(10),
      m_retryDelayMs(2000),
      m_supportsPiggyback(false),
      m_useModernDrm(false),
      m_epgMode(EPGManager::EpgMode::Backend),
      m_epgServiceUrl("http://localhost:8080") {
  kodi::Log(ADDON_LOG_INFO, "Ultimate PVR Client starting...");

  // Initialize managers
  m_providerManager = std::make_unique<ProviderManager>();
  {
    const std::string userDir = kodi::addon::GetUserPath();
    if (!kodi::vfs::DirectoryExists(userDir)) kodi::vfs::CreateDirectory(userDir);
    m_providerManager->LoadLocalSelection(kodi::addon::GetUserPath("provider_selection.json"));
  }
  m_channelManager = std::make_unique<ChannelManager>();
  m_channelManager->SetResolutionFilter(
      static_cast<ResolutionFilter>(kodi::addon::GetSettingInt("resolution_filter", 0)));
  m_epgManager = std::make_unique<EPGManager>();
  m_recordingManager = std::make_unique<RecordingManager>();
  m_timerManager = std::make_unique<TimerManager>();

  DetectInputstreamVersion();

  // 30900 = "Select providers..." (strings.po). A SETTING hook is shown by Kodi as an
  // action button in this addon's settings dialog (Kodi versions that support settings
  // hooks). For other versions see the "provider_selection" trigger in SetSetting().
  AddMenuHook(kodi::addon::PVRMenuhook(1, 30900, PVR_MENUHOOK_SETTING));

  {
    std::lock_guard<std::mutex> lock(m_configMutex);
    m_backendUrl = kodi::addon::GetSettingString("backend_url", "127.0.0.1");
    m_backendPort = kodi::addon::GetSettingInt("backend_port", 7777);
    m_apiKey = kodi::addon::GetSettingString("api_key", "");
    m_customHeaders = kodi::addon::GetSettingString("custom_headers", "");
    m_epgServiceUrl = kodi::addon::GetSettingString("epg_service_url", "http://localhost:8080");
  }
  m_maxRetries = kodi::addon::GetSettingInt("retry_attempts", 10);
  m_retryDelayMs = kodi::addon::GetSettingInt("retry_delay", 2000);

  // EPG mode. One-time migration from the old boolean "epg_enabled" (hidden, kept in
  // settings.xml so its value is still readable): true -> External (2), then reset the
  // legacy flag so it never overrides the user's later choice. false -> keep epg_mode
  // as is (default Backend, same behaviour the old "false" had).
  if (kodi::addon::GetSettingBoolean("epg_enabled", false)) {
    kodi::addon::SetSettingInt("epg_mode", static_cast<int>(EPGManager::EpgMode::External));
    kodi::addon::SetSettingBoolean("epg_enabled", false);
    kodi::Log(ADDON_LOG_INFO, "Migrated legacy epg_enabled=true to epg_mode=External");
  }
  m_epgMode = ClampEpgMode(kodi::addon::GetSettingInt("epg_mode", 1));

  // Backend discovery and all initial data loading happen on a background
  // thread (see InitializeAsync) rather than here, so a slow or unreachable
  // backend cannot block Kodi's PVR-client construction. With
  // m_maxRetries=10 and exponential-ish backoff (retryDelayMs * attempt),
  // doing this synchronously in the constructor could block for close to two
  // minutes, which risks Kodi's own watchdog marking the addon unresponsive.
  m_initThread = std::thread(&CPVRUltimate::InitializeAsync, this);
}

CPVRUltimate::~CPVRUltimate() {
  kodi::Log(ADDON_LOG_INFO, "Ultimate PVR Client stopping...");
  EnsureInitThreadStopped();
  if (m_initThread.joinable()) {
    m_initThread.join();
  }
  if (m_uiThread.joinable()) {
    m_uiThread.join();
  }
}

void CPVRUltimate::EnsureInitThreadStopped() {
  m_stopInit = true;
  m_initCv.notify_all();

  std::unique_lock<std::mutex> lock(m_initMutex);
  m_initCv.wait_for(lock, std::chrono::seconds(15), [this]() { return !m_initRunning.load(); });
}

void CPVRUltimate::InitializeAsync() {
  m_stopInit = false;
  m_initRunning = true;
  kodi::Log(ADDON_LOG_INFO, "Background initialization started...");

  // NEW: providers that delivered no usable channel answer this round;
  // retried at the end of this function (never drops channels).
  std::vector<std::string> failedChannelProviders;

  try {
    auto httpGet = [this](const std::string& endpoint) -> std::string {
      return this->HttpGet(this->BuildApiUrl(endpoint));
    };
    auto parseJson = [](const std::string& response, nlohmann::json& doc) -> bool {
      return Utils::ParseJsonResponse(response, doc);
    };

    if (WaitForBackend(parseJson)) {
      DetectBackendCapabilities();

      // First start without a stored selection: ask BEFORE warm-up/channel loading, so
      // deselected providers are never loaded at all.
      if (m_stopInit.load()) { m_initRunning = false; m_initCv.notify_all(); return; }
      MaybeRunFirstStartSelection(httpGet, parseJson);

      // NEW: right after a backend restart some providers are still loading
      // their channel lists (state "warming"). Kodi's initial PVR import runs
      // concurrently with this thread, so wait a bounded time for the lists
      // to be complete before loading channels.
      if (m_stopInit.load()) { m_initRunning = false; m_initCv.notify_all(); return; }
      WaitForBackendWarmup(httpGet, parseJson, 60000);

      const auto& providers = m_providerManager->GetProviders();

      if (m_stopInit.load()) { m_initRunning = false; m_initCv.notify_all(); return; }
      if (!m_channelManager->LoadChannels(providers, httpGet, parseJson, &failedChannelProviders)) {
        kodi::Log(ADDON_LOG_ERROR, "Failed to load channels");
      }

      if (m_stopInit.load()) { m_initRunning = false; m_initCv.notify_all(); return; }
      if (!m_timerManager->LoadTimerTypes(providers, httpGet, parseJson)) {
        kodi::Log(ADDON_LOG_WARNING, "Failed to load timer types");
      }

      if (m_stopInit.load()) { m_initRunning = false; m_initCv.notify_all(); return; }
      if (!m_recordingManager->LoadRecordings(providers, httpGet, parseJson)) {
        kodi::Log(ADDON_LOG_WARNING, "Failed to load recordings or none available");
      }

      if (m_stopInit.load()) { m_initRunning = false; m_initCv.notify_all(); return; }
      if (!m_timerManager->LoadTimers(providers, httpGet, parseJson)) {
        kodi::Log(ADDON_LOG_WARNING, "Failed to load timers or none available");
      }
    }
  } catch (const std::exception& e) {
    kodi::Log(ADDON_LOG_ERROR, "Background initialization failed: %s", e.what());
    kodi::QueueNotification(QUEUE_ERROR, "PVR Ultimate", std::string("Initialization failed: ") + e.what());
  } catch (...) {
    kodi::Log(ADDON_LOG_ERROR, "Background initialization failed: unknown exception");
    kodi::QueueNotification(QUEUE_ERROR, "PVR Ultimate", "Initialization failed");
  }

  int channelCount = m_channelManager->GetChannelsAmount();
  int recordingCount = m_recordingManager->GetRecordingsAmount(false);
  int timerCount = m_timerManager->GetTimersAmount();
  kodi::Log(ADDON_LOG_INFO, "Ultimate PVR Client loaded %d channels, %d recordings, %d timers",
            channelCount, recordingCount, timerCount);

  m_initialized = true;
  m_initRunning = false;
  m_initCv.notify_all();

  // Kodi's initial PVR import runs concurrently with this background load
  // (that's the whole point of doing this off the constructor thread), so
  // it will very likely call GetChannels()/GetProviders()/etc. before
  // m_initialized flips true above and get an error via IsReady() gating
  // (never an empty success, which would make it delete its data). Nothing
  // else tells Kodi to re-check afterwards - these Trigger*Update() calls
  // are what asks Kodi to re-fetch now that data actually exists. Skipped
  // entirely if init was cancelled (stop/shutdown/OnSystemWake reload) so
  // a torn-down instance doesn't fire callbacks into a dead PVR manager.
  if (!m_stopInit.load()) {
    TriggerChannelUpdate();
    TriggerChannelGroupsUpdate();
    TriggerProvidersUpdate();
    TriggerRecordingUpdate();
    TriggerTimerUpdate();
  }

  // NEW: some providers gave no channels (auth not ready, upstream outage,
  // still warming). Retry them with growing delays; the retry loop never
  // drops a channel (LoadChannels keeps old entries for failed providers).
  if (!m_stopInit.load() && (!failedChannelProviders.empty() || !m_channelManager->IsComplete())) {
    RetryIncompleteChannels(failedChannelProviders);
  }
}

bool CPVRUltimate::SleepInterruptible(int ms) {
  for (int waited = 0; waited < ms; waited += 200) {
    if (m_stopInit.load()) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
  }
  return !m_stopInit.load();
}

bool CPVRUltimate::WaitForBackend(
    const std::function<bool(const std::string&, nlohmann::json&)>& parseJson) {
  // Single attempts, so that stopping the addon is not held up by HttpGet's retries.
  // The URL is rebuilt each time, which picks up corrected connection settings.
  auto httpGetOnce = [this](const std::string& endpoint) -> std::string {
    return this->HttpGetNoRetry(this->BuildApiUrl(endpoint));
  };
  int delayMs = std::max(m_retryDelayMs.load(), 1000);
  for (int attempt = 1; !m_stopInit.load(); ++attempt) {
    if (m_providerManager->LoadProviders(httpGetOnce, parseJson)) {
      m_backendAvailable = true;
      return true;
    }
    if (attempt == 5) {
      kodi::QueueNotification(QUEUE_WARNING, "PVR Ultimate", "Backend unavailable - check connection settings");
    }
    if (!SleepInterruptible(delayMs)) break;
    delayMs = std::min(delayMs * 2, 60000);
  }
  return false;
}

void CPVRUltimate::WaitForBackendWarmup(const std::function<std::string(const std::string&)>& httpGet,
                                        const std::function<bool(const std::string&, nlohmann::json&)>& parseJson,
                                        int timeoutMs) {
  const int stepMs = 2000;
  for (int waited = 0; waited < timeoutMs; waited += stepMs) {
    bool warming = false;
    for (const auto& p : m_providerManager->GetProviders()) {
      if (p.enabled && p.channelState == "warming") { warming = true; break; }
    }
    if (!warming) return;
    kodi::Log(ADDON_LOG_INFO, "Backend is still loading channel lists, waiting...");
    if (!SleepInterruptible(stepMs)) return;
    if (!m_providerManager->LoadProviders(httpGet, parseJson)) return;
  }
}

void CPVRUltimate::RetryIncompleteChannels(std::vector<std::string> failed) {
  static const int kDelaysSec[] = {30, 60, 120, 300, 600};

  auto httpGet = [this](const std::string& endpoint) -> std::string {
    return this->HttpGet(this->BuildApiUrl(endpoint));
  };
  auto parseJson = [](const std::string& response, nlohmann::json& doc) -> bool {
    return Utils::ParseJsonResponse(response, doc);
  };

  constexpr size_t kSteps = sizeof(kDelaysSec) / sizeof(kDelaysSec[0]);
  // While the list is incomplete Kodi only gets errors, so keep trying for as long as
  // that lasts. Stragglers with retained channels are given up after the schedule.
  for (size_t attempt = 0; !failed.empty() || !m_channelManager->IsComplete(); ++attempt) {
    if (attempt >= kSteps && m_channelManager->IsComplete()) return;
    const int delaySec = kDelaysSec[std::min(attempt, kSteps - 1)];
    kodi::Log(ADDON_LOG_INFO, "Channel list incomplete or stale, retrying in %d s", delaySec);
    if (!SleepInterruptible(delaySec * 1000)) return;
    if (!m_providerManager->LoadProviders(httpGet, parseJson)) continue;
    WaitForBackendWarmup(httpGet, parseJson, 30000);

    const auto& providers = m_providerManager->GetProviders();
    const int before = m_channelManager->GetChannelsAmount();
    const bool wasComplete = m_channelManager->IsComplete();
    std::vector<std::string> stillFailed;
    m_channelManager->LoadChannels(providers, httpGet, parseJson, &stillFailed);
    failed = std::move(stillFailed);

    if (m_channelManager->GetChannelsAmount() != before ||
        m_channelManager->IsComplete() != wasComplete) {
      TriggerChannelUpdate();
      TriggerChannelGroupsUpdate();
    }
  }
}

void CPVRUltimate::DetectInputstreamVersion() {
  m_useModernDrm = false;

  std::string isaVersion;
  bool isaEnabled = false;
  m_isaAvailable = false;
  if (kodi::IsAddonAvailable("inputstream.adaptive", isaVersion, isaEnabled)) {
    m_isaAvailable = isaEnabled;
    int isaMajor = 0;
    std::istringstream(isaVersion) >> isaMajor;
    m_useModernDrm = (isaMajor >= 20);
    kodi::Log(ADDON_LOG_INFO, "inputstream.adaptive version: %s, enabled: %s, modern DRM: %s",
              isaVersion.c_str(), isaEnabled ? "yes" : "no", m_useModernDrm.load() ? "yes" : "no");
  } else {
    kodi::Log(ADDON_LOG_WARNING,
              "inputstream.adaptive not detected, defaulting to legacy DRM properties");
  }
}

void CPVRUltimate::DetectBackendCapabilities() {
  // The backend (Bottle) has no /api/version endpoint - confirmed 404 - so
  // there is nothing to probe here. The backend is confirmed to support
  // piggybacking DRM configs / stream headers into manifest responses
  // (drm_configs_base64 / stream_headers_base64 fields). HttpGetWithHeaders
  // degrades safely to the non-piggyback path if a given response omits
  // those fields, so hardcoding this is safe even for responses that don't
  // include them.
  m_supportsPiggyback = true;
  kodi::Log(ADDON_LOG_INFO, "Header piggyback enabled (hardcoded, backend confirmed supported)");
}

bool CPVRUltimate::RetryBackendCall(const std::string& operationName) {
  // HttpGet now retries internally (see HttpGet), so this no longer loops
  // itself - doing so would multiply attempts to maxRetries^2 and stack two
  // independent backoff delays on top of each other.
  std::string testUrl = BuildApiUrl("/api/providers");
  std::string response = HttpGet(testUrl);
  if (!response.empty()) {
    kodi::Log(ADDON_LOG_INFO, "Backend connection established for %s", operationName.c_str());
    m_backendAvailable = true;
    return true;
  }
  kodi::Log(ADDON_LOG_ERROR, "Backend unavailable for %s after %d attempts",
            operationName.c_str(), m_maxRetries.load() + 1);
  m_backendAvailable = false;
  return false;
}

void CPVRUltimate::SleepMs(int milliseconds) {
  std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
}

ADDON_STATUS CPVRUltimate::SetSetting(const std::string& settingName,
                                       const kodi::addon::CSettingValue& settingValue) {
  kodi::Log(ADDON_LOG_DEBUG, "Setting changed: %s", settingName.c_str());

  if (settingName == "backend_url") {
    std::lock_guard<std::mutex> lock(m_configMutex);
    m_backendUrl = settingValue.GetString();
    kodi::Log(ADDON_LOG_INFO, "Backend URL changed to: %s", m_backendUrl.c_str());
    return ADDON_STATUS_NEED_RESTART;
  }
  else if (settingName == "backend_port") {
    std::lock_guard<std::mutex> lock(m_configMutex);
    m_backendPort = settingValue.GetInt();
    kodi::Log(ADDON_LOG_INFO, "Backend port changed to: %d", m_backendPort);
    return ADDON_STATUS_NEED_RESTART;
  }
  else if (settingName == "retry_attempts") {
    m_maxRetries = settingValue.GetInt();
    kodi::Log(ADDON_LOG_INFO, "Retry attempts changed to: %d", m_maxRetries.load());
    return ADDON_STATUS_OK;
  }
  else if (settingName == "retry_delay") {
    m_retryDelayMs = settingValue.GetInt();
    kodi::Log(ADDON_LOG_INFO, "Retry delay changed to: %dms", m_retryDelayMs.load());
    return ADDON_STATUS_OK;
  }
  else if (settingName == "epg_mode") {
    m_epgMode = ClampEpgMode(settingValue.GetInt());
    kodi::Log(ADDON_LOG_INFO, "EPG mode changed to: %d", static_cast<int>(m_epgMode.load()));
    return ADDON_STATUS_OK;
  }
  else if (settingName == "epg_enabled") {
    // Legacy hidden setting, only used for the one-time migration in the constructor.
    return ADDON_STATUS_OK;
  }
  else if (settingName == "api_key") {
    std::lock_guard<std::mutex> lock(m_configMutex);
    m_apiKey = settingValue.GetString();
    kodi::Log(ADDON_LOG_INFO, "API key changed");
    return ADDON_STATUS_NEED_RESTART;
  }
  else if (settingName == "custom_headers") {
    std::lock_guard<std::mutex> lock(m_configMutex);
    m_customHeaders = settingValue.GetString();
    kodi::Log(ADDON_LOG_INFO, "Custom headers changed");
    return ADDON_STATUS_NEED_RESTART;
  }
  else if (settingName == "resolution_filter") {
    m_channelManager->SetResolutionFilter(static_cast<ResolutionFilter>(settingValue.GetInt()));
    kodi::Log(ADDON_LOG_INFO, "Resolution filter changed to: %d", settingValue.GetInt());
    return ADDON_STATUS_NEED_RESTART;
  }
  else if (settingName == "provider_selection") {
    // Optional trigger for Kodi versions without settings hooks. Kodi hands setting
    // values to the addon only when the settings dialog is confirmed with OK, so the
    // selection dialog opens right after that. Never block Kodi's GUI thread here.
    if (settingValue.GetBoolean() && !m_providerDialogOpen.load()) {
      if (m_uiThread.joinable()) m_uiThread.join();  // previous run is done (dialog not open)
      m_uiThread = std::thread([this]() {
        ShowProviderSelection();
        kodi::addon::SetSettingBoolean("provider_selection", false);  // behave like a button
      });
    }
    return ADDON_STATUS_OK;
  }
  else if (settingName == "epg_service_url") {
    std::lock_guard<std::mutex> lock(m_configMutex);
    m_epgServiceUrl = settingValue.GetString();
    kodi::Log(ADDON_LOG_INFO, "EPG service URL changed to: %s", m_epgServiceUrl.c_str());
    return ADDON_STATUS_OK;
  }

  return ADDON_STATUS_OK;
}

std::string CPVRUltimate::BuildApiUrl(const std::string& endpoint) {
  std::lock_guard<std::mutex> lock(m_configMutex);
  std::ostringstream url;
  // Use http for local development, can be configurable
  url << "http://" << m_backendUrl << ":" << m_backendPort << endpoint;
  return url.str();
}

std::string CPVRUltimate::HttpSendRequest(const std::string& url, const std::string& method, const std::string& body,
                                          bool* opened) {
  if (opened) *opened = false;
  kodi::Log(ADDON_LOG_DEBUG, "HTTP %s: %s", method.c_str(), Utils::RedactUrl(url).c_str());

  std::string apiKey, customHeaders;
  {
    std::lock_guard<std::mutex> lock(m_configMutex);
    apiKey = m_apiKey;
    customHeaders = m_customHeaders;
  }

  // 1. Basis-URL vorbereiten und den ersten Header mit '|' anhängen
  std::string formattedUrl = url + "|Content-Type=application/json";

  // 2. HTTP-Methode anhängen (falls nicht GET)
  if (method != "GET") {
    formattedUrl += "&customrequest=" + method;
  }

  // 3. Body anhängen (muss URL-encoded sein!)
  // TEMP DIAGNOSTIC: tag every request with a correlation ID so the resulting
  // backend log line can be matched to this exact client-side log line with
  // certainty, instead of guessing from timestamp proximity (which is how we
  // likely mismatched a garbage-body log against an unrelated request last
  // round).
  static std::atomic<unsigned int> s_requestCounter{0};
  std::string requestId = std::to_string(static_cast<long long>(time(nullptr))) +
                           "-" + std::to_string(s_requestCounter.fetch_add(1));
  formattedUrl += "&X-Request-Id=" + requestId;

  if (!body.empty()) {
    // postdata must be base64 per Kodi's documented CURL protocol-option
    // contract (see comment on Utils::Base64Encode) - but like every other
    // value on this URL (Authorization etc. below), it also needs
    // percent-encoding so Kodi's own '|'/'&'/'='-delimited option parser
    // doesn't misinterpret base64's '+', '/', '=' characters as URL syntax
    // before it ever gets to the postdata-specific base64 decode.
    std::string encodedBody = Utils::UrlEncode(Utils::Base64Encode(body));
    kodi::Log(ADDON_LOG_DEBUG,
              "HttpSendRequest[%s]: raw body (%zu bytes): %s",
              requestId.c_str(), body.size(), body.c_str());
    kodi::Log(ADDON_LOG_DEBUG,
              "HttpSendRequest[%s]: base64+url-encoded postdata (%zu bytes): %s",
              requestId.c_str(), encodedBody.size(), encodedBody.c_str());
    formattedUrl += "&postdata=" + encodedBody;
  } else {
    kodi::Log(ADDON_LOG_DEBUG, "HttpSendRequest[%s]: no body", requestId.c_str());
  }

  // 4. Auth/custom headers - restored: these were dropped entirely by the
  // rapidjson migration (no Authorization header was ever sent, and
  // custom_headers was ignored), which would silently break any backend
  // that requires an API key.
  if (!apiKey.empty()) {
    formattedUrl += "&Authorization=" + Utils::UrlEncode("Bearer " + apiKey);
  }
  if (!customHeaders.empty()) {
    // The custom_headers setting predates this restore and may still be
    // entered in the pre-migration "|Header1=value1|Header2=value2" style
    // (a leading '|' with '|'-separated pairs), rather than the
    // '&'-separated style the rest of this URL now uses consistently.
    // Normalize both to the '&'-separated form Kodi expects after the
    // first '|' so either input format works.
    std::string normalized = customHeaders;
    if (!normalized.empty() && normalized.front() == '|') {
      normalized.erase(0, 1);
    }
    std::replace(normalized.begin(), normalized.end(), '|', '&');
    if (!normalized.empty()) {
      formattedUrl += "&" + normalized;
    }
  }

  kodi::vfs::CFile file;

  // 5. Datei/URL direkt öffnen (Kodi parst die Optionen automatisch heraus)
  if (!file.OpenFile(formattedUrl, ADDON_READ_NO_CACHE)) {
    kodi::Log(ADDON_LOG_ERROR, "Failed to open URL: %s", Utils::RedactUrl(url).c_str());
    return "";
  }

  if (opened) *opened = true;

  std::string content;
  char buffer[16384]; // Increased from 1024 for better performance
  ssize_t bytesRead;
  while ((bytesRead = file.Read(buffer, sizeof(buffer))) > 0) {
    content.append(buffer, bytesRead);
  }
  file.Close();
  return content;
}

std::string CPVRUltimate::HttpGet(const std::string& url) {
  // Restored per-request retry (dropped in the rapidjson migration - only
  // RetryBackendCall's initial connectivity probe retried; every ordinary
  // data load, including provider/channel/recording/timer loads, was a
  // single-shot request with no retry at all).
  int maxRetries = m_maxRetries.load();
  int retryDelay = m_retryDelayMs.load();
  std::string response;
  for (int attempt = 0; attempt <= maxRetries; ++attempt) {
    response = HttpSendRequest(url, "GET", "");
    if (!response.empty()) return response;
    if (attempt < maxRetries) {
      SleepMs(retryDelay);
    }
  }
  return response;
}

std::string CPVRUltimate::HttpGetNoRetry(const std::string& url) {
  return HttpSendRequest(url, "GET", "");
}

bool CPVRUltimate::HttpDelete(const std::string& url) {
  // The backend answers a successful DELETE with 204 No Content, i.e. an empty body:
  // success is "request accepted", not "non-empty response".
  bool opened = false;
  HttpSendRequest(url, "DELETE", "", &opened);
  if (!opened) {
    kodi::Log(ADDON_LOG_ERROR, "HTTP DELETE failed: %s", Utils::RedactUrl(url).c_str());
    return false;
  }
  return true;
}

bool CPVRUltimate::HttpPost(const std::string& url, const std::string& body) {
  std::string resp = HttpSendRequest(url, "POST", body);
  if (resp.empty()) {
    kodi::Log(ADDON_LOG_ERROR, "HTTP POST failed: %s", Utils::RedactUrl(url).c_str());
    return false;
  }
  return true;
}

bool CPVRUltimate::HttpPut(const std::string& url, const std::string& body) {
  std::string resp = HttpSendRequest(url, "PUT", body);
  if (resp.empty()) {
    kodi::Log(ADDON_LOG_ERROR, "HTTP PUT failed: %s", Utils::RedactUrl(url).c_str());
    return false;
  }
  return true;
}

bool CPVRUltimate::HttpGetWithHeaders(const std::string& url,
                                       std::string& response,
                                       std::string& drmConfigsBase64,
                                       std::string& streamHeadersBase64) {
  response = HttpGet(url);
  if (response.empty()) return false;

  nlohmann::json doc;
  if (Utils::ParseJsonResponse(response, doc) && doc.is_object()) {
    if (doc.contains("drm_configs_base64") && doc["drm_configs_base64"].is_string()) {
      drmConfigsBase64 = doc["drm_configs_base64"].get<std::string>();
    }
    if (doc.contains("stream_headers_base64") && doc["stream_headers_base64"].is_string()) {
      streamHeadersBase64 = doc["stream_headers_base64"].get<std::string>();
    }
    return true;
  }
  return false;
}

std::string CPVRUltimate::GetManifestUrl(const std::string& provider, const std::string& channelId) {
  return BuildApiUrl("/api/providers/" + Utils::UrlPathEncode(provider) + "/channels/" + Utils::UrlPathEncode(channelId) + "/manifest");
}

DRMConfig CPVRUltimate::GetDRMConfig(const std::string& provider, const std::string& channelId,
                                     bool isRecording) {
  DRMConfig config;
  std::string entityPath = isRecording ? "/recordings/" : "/channels/";
  std::string response = HttpGetNoRetry(BuildApiUrl("/api/providers/" + Utils::UrlPathEncode(provider) + entityPath + Utils::UrlPathEncode(channelId) + "/drm"));
  if (response.empty()) return config;

  nlohmann::json document;
  if (!Utils::ParseJsonResponse(response, document)) return config;

  if (document.contains("drm_configs") && document["drm_configs"].is_object()) {
    const nlohmann::json& drmConfigs = document["drm_configs"];

    std::vector<std::pair<std::string, int>> drmSystems;
    for (auto it = drmConfigs.begin(); it != drmConfigs.end(); ++it) {
      int priority = 1;
      if (it.value().is_object() && it.value().contains("priority") && it.value()["priority"].is_number_integer()) {
        priority = it.value()["priority"].get<int>();
      }
      drmSystems.emplace_back(it.key(), priority);
    }

    if (!drmSystems.empty()) {
      auto selected = std::ranges::min_element(drmSystems,
                                               [](const auto& a, const auto& b) {
                                                 return a.second < b.second;
                                               });
      config.system = selected->first;
      const nlohmann::json& drmData = drmConfigs[selected->first];
      config.priority = selected->second;

      if (drmData.contains("license") && drmData["license"].is_object()) {
        const nlohmann::json& license = drmData["license"];
        if (license.contains("server_url") && license["server_url"].is_string())
          config.license.serverUrl = license["server_url"].get<std::string>();
        if (license.contains("req_headers") && license["req_headers"].is_string())
          config.license.reqHeaders = license["req_headers"].get<std::string>();
        if (license.contains("req_data") && license["req_data"].is_string())
          config.license.reqData = license["req_data"].get<std::string>();
        if (license.contains("server_certificate") && license["server_certificate"].is_string())
          config.license.serverCertificate = license["server_certificate"].get<std::string>();
        if (license.contains("wrapper") && license["wrapper"].is_string())
          config.license.wrapper = license["wrapper"].get<std::string>();
        if (license.contains("unwrapper") && license["unwrapper"].is_string())
          config.license.unwrapper = license["unwrapper"].get<std::string>();
      }
    }
  }
  return config;
}

nlohmann::json CPVRUltimate::GetDRMConfigJson(const std::string& provider, const std::string& channelId,
                                              bool isRecording) {
  nlohmann::json drmConfigs = nlohmann::json::object();
  std::string entityPath = isRecording ? "/recordings/" : "/channels/";
  std::string response = HttpGetNoRetry(BuildApiUrl("/api/providers/" + Utils::UrlPathEncode(provider) + entityPath + Utils::UrlPathEncode(channelId) + "/drm"));
  if (response.empty()) return drmConfigs;

  nlohmann::json document;
  if (!Utils::ParseJsonResponse(response, document)) return drmConfigs;

  if (document.contains("drm_configs") && document["drm_configs"].is_object()) {
    // nlohmann::json values are regular value types - a plain assignment deep-copies
    // the sub-object, unlike rapidjson's Document/Value split which requires an
    // explicit CopyFrom(source, allocator) call to move data between documents.
    drmConfigs = document["drm_configs"];
  }
  return drmConfigs;
}

void CPVRUltimate::ApplyDRMProperties(std::vector<kodi::addon::PVRStreamProperty>& properties,
                                      const std::string& provider, const std::string& channelId,
                                      bool useCdm, const std::string& drmConfigsBase64,
                                      bool isRecording) {
  bool drmConfigured = false;

  if (!drmConfigsBase64.empty()) {
    std::string decodedDrm = Utils::Base64Decode(drmConfigsBase64);
    if (!decodedDrm.empty()) {
      nlohmann::json drmDoc;
      if (Utils::ParseJsonResponse(decodedDrm, drmDoc) && drmDoc.is_object()) {
        // The backend signals a clear stream with {"none": {...}}. That is not a DRM
        // system ISA knows - don't hand it over, and don't do a /drm lookup either.
        if (drmDoc.size() == 1 && drmDoc.contains("none")) return;
        if (m_useModernDrm.load()) {
          properties.emplace_back("inputstream.adaptive.drm", drmDoc.dump());
        } else {
          std::string legacyDrm = Utils::ConvertDrmJsonToLegacy(drmDoc);
          if (!legacyDrm.empty()) properties.emplace_back("inputstream.adaptive.drm_legacy", legacyDrm);
        }
        drmConfigured = true;
      }
    }
  }

  if (!drmConfigured && useCdm) {
    if (m_useModernDrm.load()) {
      nlohmann::json drmConfigs = GetDRMConfigJson(provider, channelId, isRecording);
      if (!drmConfigs.empty()) {
        properties.emplace_back("inputstream.adaptive.drm", drmConfigs.dump());
      }
    } else {
      DRMConfig drmConfig = GetDRMConfig(provider, channelId, isRecording);
      if (!drmConfig.system.empty() && !drmConfig.license.serverUrl.empty()) {
        std::string legacy = drmConfig.system + "|" + drmConfig.license.serverUrl;
        if (!drmConfig.license.reqHeaders.empty()) legacy += "|" + drmConfig.license.reqHeaders;
        if (!drmConfig.license.reqData.empty()) legacy += "|" + drmConfig.license.reqData;
        properties.emplace_back("inputstream.adaptive.drm_legacy", legacy);
      }
    }
  }
}

// ============================================================================
// PVR Capability Methods
// ============================================================================

PVR_ERROR CPVRUltimate::GetCapabilities(kodi::addon::PVRCapabilities& capabilities) {
  capabilities.SetSupportsEPG(true);
  capabilities.SetSupportsTV(true);
  capabilities.SetSupportsRadio(true);
  capabilities.SetSupportsRecordings(true);
  capabilities.SetSupportsRecordingsDelete(true);
  // Note: SetSupportsRecordingsPlay was removed in newer Kodi versions
  // Recordings play capability is implied by SetSupportsRecordings(true)
  // capabilities.SetSupportsRecordingsPlay(true); // Commented for Kodi 21+ compatibility
  capabilities.SetSupportsTimers(true);
  capabilities.SetSupportsChannelGroups(true);
  capabilities.SetSupportsProviders(true);
  capabilities.SetSupportsRecordingPlayCount(true);
  capabilities.SetSupportsLastPlayedPosition(true);
  capabilities.SetSupportsRecordingsRename(false);
  capabilities.SetSupportsRecordingsUndelete(false);
  capabilities.SetSupportsChannelScan(false);
  capabilities.SetHandlesInputStream(false);
  capabilities.SetHandlesDemuxing(false);
  return PVR_ERROR_NO_ERROR;
}

PVR_ERROR CPVRUltimate::GetBackendName(std::string& name) {
  name = "Ultimate PVR Backend";
  return PVR_ERROR_NO_ERROR;
}

PVR_ERROR CPVRUltimate::GetBackendVersion(std::string& version) {
  version = "1.0.0";
  return PVR_ERROR_NO_ERROR;
}

PVR_ERROR CPVRUltimate::GetConnectionString(std::string& connection) {
  std::lock_guard<std::mutex> lock(m_configMutex);
  connection = m_backendUrl + ":" + std::to_string(m_backendPort);
  return PVR_ERROR_NO_ERROR;
}

PVR_ERROR CPVRUltimate::GetDriveSpace(uint64_t& total, uint64_t& used) {
  total = 1024 * 1024 * 1024;
  used = 512 * 1024 * 1024;
  return PVR_ERROR_NO_ERROR;
}

PVR_ERROR CPVRUltimate::OnSystemWake() {
  kodi::Log(ADDON_LOG_INFO, "System woke up. Reloading PVR data...");

  EnsureInitThreadStopped();
  if (m_initThread.joinable()) {
    m_initThread.join();
  }

  m_initialized = false;
  m_initThread = std::thread(&CPVRUltimate::InitializeAsync, this);

  return PVR_ERROR_NO_ERROR;
}

// ============================================================================
// Provider Methods
// ============================================================================

PVR_ERROR CPVRUltimate::GetProvidersAmount(int& amount) {
  if (!IsReady()) { amount = 0; return PVR_ERROR_NO_ERROR; }
  amount = m_providerManager->GetProvidersAmount();
  return PVR_ERROR_NO_ERROR;
}

PVR_ERROR CPVRUltimate::GetProviders(kodi::addon::PVRProvidersResultSet& results) {
  if (!IsReady()) return PVR_ERROR_SERVER_ERROR;
  m_providerManager->GetProviders(results);
  return PVR_ERROR_NO_ERROR;
}

// ============================================================================
// Channel Methods
// ============================================================================

PVR_ERROR CPVRUltimate::GetChannelsAmount(int& amount) {
  if (!IsReady()) { amount = 0; return PVR_ERROR_NO_ERROR; }
  amount = m_channelManager->GetChannelsAmount();
  return PVR_ERROR_NO_ERROR;
}

PVR_ERROR CPVRUltimate::GetChannels(bool radio, kodi::addon::PVRChannelsResultSet& results) {
  if (!IsReady()) return PVR_ERROR_SERVER_ERROR;
  // Kodi adds/updates what it receives even with an error, but then removes nothing.
  return m_channelManager->GetChannels(radio, results) ? PVR_ERROR_NO_ERROR : PVR_ERROR_SERVER_ERROR;
}

#ifdef ULTIMATE_HAS_PVR_SOURCE
PVR_ERROR CPVRUltimate::GetChannelStreamProperties(
    const kodi::addon::PVRChannel& channel,
    PVR_SOURCE source,
    std::vector<kodi::addon::PVRStreamProperty>& properties) {
#else
PVR_ERROR CPVRUltimate::GetChannelStreamProperties(
    const kodi::addon::PVRChannel& channel,
    std::vector<kodi::addon::PVRStreamProperty>& properties) {
#endif

  std::string provider, channelId;
  bool useCdm = true;
  UltimateChannel ultimateChannel;

  if (!IsReady()) {
    kodi::Log(ADDON_LOG_WARNING, "GetChannelStreamProperties called before ready");
    return PVR_ERROR_SERVER_ERROR;
  }

  if (!m_isaAvailable.load()) {
    // The user may have installed/enabled it since startup - re-check before giving up.
    DetectInputstreamVersion();
    if (!m_isaAvailable.load()) {
      kodi::Log(ADDON_LOG_ERROR, "inputstream.adaptive is missing or disabled - HLS/DASH playback impossible");
      kodi::QueueNotification(QUEUE_ERROR, "PVR Ultimate", kodi::addon::GetLocalizedString(30920, "inputstream.adaptive is missing or disabled"));
      return PVR_ERROR_FAILED;
    }
  }

  if (!m_channelManager->GetChannelByUid(channel.GetUniqueId(), ultimateChannel)) {
    return PVR_ERROR_SERVER_ERROR;
  }
  provider = ultimateChannel.provider;
  channelId = ultimateChannel.channelId;
  useCdm = ultimateChannel.useCdm;

  if (!m_backendAvailable.load() && !RetryBackendCall("stream playback")) {
    return PVR_ERROR_SERVER_ERROR;
  }

  std::string manifestApiUrl = GetManifestUrl(provider, channelId);
  std::string response, drmConfigsBase64, streamHeadersBase64;

  if (m_supportsPiggyback.load()) {
    if (!HttpGetWithHeaders(manifestApiUrl, response, drmConfigsBase64, streamHeadersBase64)) {
      return PVR_ERROR_SERVER_ERROR;
    }
  } else {
    response = HttpGet(manifestApiUrl);
    if (response.empty()) return PVR_ERROR_SERVER_ERROR;
  }

  nlohmann::json document;
  if (!Utils::ParseJsonResponse(response, document)) return PVR_ERROR_SERVER_ERROR;

  std::string manifestUrl;
  if (document.contains("manifest_url") && document["manifest_url"].is_string()) {
    manifestUrl = document["manifest_url"].get<std::string>();
  } else return PVR_ERROR_SERVER_ERROR;

  properties.emplace_back(PVR_STREAM_PROPERTY_INPUTSTREAM, "inputstream.adaptive");
  properties.emplace_back(PVR_STREAM_PROPERTY_STREAMURL, manifestUrl);
  std::string formatHint = ultimateChannel.streamingFormat;
  if (document.contains("stream_format") && document["stream_format"].is_string())
    formatHint = document["stream_format"].get<std::string>();  // authoritative: comes with the manifest
  Utils::ApplyManifestTypeProperties(properties, manifestUrl, formatHint);

  ApplyDRMProperties(properties, provider, channelId, useCdm, drmConfigsBase64);
  ApplyStreamHeaders(properties, streamHeadersBase64);

  return PVR_ERROR_NO_ERROR;
}

void CPVRUltimate::ApplyStreamHeaders(std::vector<kodi::addon::PVRStreamProperty>& properties,
                                      const std::string& streamHeadersBase64) {
  if (streamHeadersBase64.empty()) return;

  std::string decodedHeaders = Utils::Base64Decode(streamHeadersBase64);
  if (decodedHeaders.empty()) return;

  nlohmann::json headersDoc;
  if (!Utils::ParseJsonResponse(decodedHeaders, headersDoc) || !headersDoc.is_object()) return;

  auto buildHeaderString = [](const nlohmann::json& obj) -> std::string {
    std::string result;
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      if (!it.value().is_string()) continue;  // skip malformed entries rather than throw
      if (!result.empty()) result += "&";
      result += it.key();
      result += "=";
      result += Utils::UrlEncode(it.value().get<std::string>());
    }
    return result;
  };

  if (headersDoc.contains("manifest") && headersDoc["manifest"].is_object()) {
    std::string manifestHeaders = buildHeaderString(headersDoc["manifest"]);
    if (!manifestHeaders.empty()) {
      properties.emplace_back("inputstream.adaptive.manifest_headers", manifestHeaders);
    }
  }
  if (headersDoc.contains("segment") && headersDoc["segment"].is_object()) {
    std::string segmentHeaders = buildHeaderString(headersDoc["segment"]);
    if (!segmentHeaders.empty()) {
      properties.emplace_back("inputstream.adaptive.stream_headers", segmentHeaders);
    }
  }
}

// ============================================================================
// Channel Group Methods
// ============================================================================

PVR_ERROR CPVRUltimate::GetChannelGroupsAmount(int& amount) {
  amount = 2;
  return PVR_ERROR_NO_ERROR;
}

PVR_ERROR CPVRUltimate::GetChannelGroups(bool radio, kodi::addon::PVRChannelGroupsResultSet& results) {
  if (radio) {
    kodi::addon::PVRChannelGroup radioGroup;
    radioGroup.SetIsRadio(true);
    radioGroup.SetGroupName("Radio Stations");
    results.Add(radioGroup);
  } else {
    kodi::addon::PVRChannelGroup tvGroup;
    tvGroup.SetIsRadio(false);
    tvGroup.SetGroupName("TV Channels");
    results.Add(tvGroup);
  }
  return PVR_ERROR_NO_ERROR;
}

PVR_ERROR CPVRUltimate::GetChannelGroupMembers(
    const kodi::addon::PVRChannelGroup& group,
    kodi::addon::PVRChannelGroupMembersResultSet& results) {

  if (!IsReady()) return PVR_ERROR_SERVER_ERROR;
  return m_channelManager->GetGroupMembers(group.GetIsRadio(), group.GetGroupName(), results)
             ? PVR_ERROR_NO_ERROR
             : PVR_ERROR_SERVER_ERROR;
}

// ============================================================================
// EPG Methods
// ============================================================================

PVR_ERROR CPVRUltimate::GetEPGForChannel(int channelUid, time_t start, time_t end,
                                         kodi::addon::PVREPGTagsResultSet& results) {
  if (!IsReady()) return PVR_ERROR_NO_ERROR;
  const EPGManager::EpgMode epgMode = m_epgMode.load();
  if (epgMode == EPGManager::EpgMode::Off) return PVR_ERROR_NO_ERROR;

  auto httpGet = [this](const std::string& endpoint) -> std::string {
    return this->HttpGet(this->BuildApiUrl(endpoint));
  };
  auto parseJson = [](const std::string& response, nlohmann::json& doc) -> bool {
    return Utils::ParseJsonResponse(response, doc);
  };
  auto getChannelByUid = [this](int uid, UltimateChannel& channel) -> bool {
    return m_channelManager->GetChannelByUid(uid, channel);
  };
  // Builds a full URL against the EPG service host and performs the request directly,
  // bypassing BuildApiUrl (which always targets the backend). The endpoint passed in by
  // EPGManager already includes any versioning prefix (e.g. "/api/v1/..."), so this lambda
  // does no path-rewriting of its own - it only owns scheme+host.
  auto httpGetAbsolute = [this](const std::string& endpoint) -> std::string {
    std::string baseUrl;
    {
      std::lock_guard<std::mutex> lock(m_configMutex);
      baseUrl = m_epgServiceUrl;
    }
    if (!baseUrl.empty() && baseUrl.back() == '/') baseUrl.pop_back();
    // Single attempt: if the external service is down we want the backend fallback
    // right away, not maxRetries*retryDelay of backoff for every channel.
    return this->HttpGetNoRetry(baseUrl + endpoint);
  };

  m_epgManager->GetEPGForChannel(channelUid, start, end, epgMode, httpGet, parseJson,
                                 getChannelByUid, results, httpGetAbsolute);
  return PVR_ERROR_NO_ERROR;
}

PVR_ERROR CPVRUltimate::IsEPGTagRecordable(const kodi::addon::PVREPGTag& tag, bool& bIsRecordable) {
  if (m_epgMode.load() == EPGManager::EpgMode::Off) {
    bIsRecordable = false;
    return PVR_ERROR_NO_ERROR;
  }
  m_epgManager->IsEPGTagRecordable(tag, bIsRecordable);
  return PVR_ERROR_NO_ERROR;
}

PVR_ERROR CPVRUltimate::IsEPGTagPlayable(const kodi::addon::PVREPGTag& tag, bool& bIsPlayable) {
  if (m_epgMode.load() == EPGManager::EpgMode::Off) {
    bIsPlayable = false;
    return PVR_ERROR_NO_ERROR;
  }
  auto getChannelInfo = [this](int uid, std::string& provider, std::string& channelId, int& catchupHours) -> bool {
    return m_channelManager->GetChannelInfo(uid, provider, channelId, catchupHours);
  };

  m_epgManager->IsEPGTagPlayable(tag, bIsPlayable, getChannelInfo);
  return PVR_ERROR_NO_ERROR;
}

PVR_ERROR CPVRUltimate::GetEPGTagStreamProperties(
    const kodi::addon::PVREPGTag& tag,
    std::vector<kodi::addon::PVRStreamProperty>& properties) {

  if (m_epgMode.load() == EPGManager::EpgMode::Off) return PVR_ERROR_NOT_IMPLEMENTED;

  if (!IsReady()) {
    kodi::Log(ADDON_LOG_WARNING, "GetEPGTagStreamProperties called before ready");
    return PVR_ERROR_SERVER_ERROR;
  }

  // Raw HttpGet - NOT wrapped with BuildApiUrl. getManifestUrl (below) already returns a
  // fully-qualified URL (same as the live channel path), so wrapping it again here would
  // double-prefix the scheme+host (e.g. "http://host:porthttp://host:port/api/...").
  auto httpGet = [this](const std::string& url) -> std::string {
    return this->HttpGet(url);
  };
  auto parseJson = [](const std::string& response, nlohmann::json& doc) -> bool {
    return Utils::ParseJsonResponse(response, doc);
  };
  auto getChannelInfo = [this](int uid, std::string& provider, std::string& channelId, int& catchupHours) -> bool {
    return m_channelManager->GetChannelInfo(uid, provider, channelId, catchupHours);
  };
  auto getChannelByUid = [this](int uid, UltimateChannel& channel) -> bool {
    return m_channelManager->GetChannelByUid(uid, channel);
  };
  auto isBackendAvailable = [this]() -> bool {
    return m_backendAvailable.load();
  };
  auto retryBackendCall = [this](const std::string& op) -> bool {
    return this->RetryBackendCall(op);
  };
  auto getManifestUrl = [this](const std::string& provider, const std::string& channelId) -> std::string {
    return this->GetManifestUrl(provider, channelId);
  };
  auto httpGetWithHeaders = [this](const std::string& url, std::string& response,
                                    std::string& drmConfigs, std::string& headers) -> bool {
    return this->HttpGetWithHeaders(url, response, drmConfigs, headers);
  };

  std::string drmConfigsBase64, streamHeadersBase64;

  bool result = m_epgManager->GetEPGTagStreamProperties(
      tag, properties, httpGet, parseJson, getChannelInfo, getChannelByUid,
      isBackendAvailable, retryBackendCall, getManifestUrl, httpGetWithHeaders,
      m_supportsPiggyback.load(), drmConfigsBase64, streamHeadersBase64);

  if (!result) return PVR_ERROR_SERVER_ERROR;

  // Apply DRM and stream headers exactly as the live channel path does: drmConfigsBase64 /
  // streamHeadersBase64 come from the manifest response when piggyback is supported, otherwise
  // ApplyDRMProperties falls back to a separate /drm lookup via useCdm.
  int channelUid = tag.GetUniqueChannelId();
  UltimateChannel channel;
  if (m_channelManager->GetChannelByUid(channelUid, channel)) {
    ApplyDRMProperties(properties, channel.provider, channel.channelId, channel.useCdm, drmConfigsBase64);
  }
  ApplyStreamHeaders(properties, streamHeadersBase64);

  return PVR_ERROR_NO_ERROR;
}

// ============================================================================
// Recording Methods
// ============================================================================

PVR_ERROR CPVRUltimate::GetRecordingsAmount(bool deleted, int& amount) {
  if (!IsReady()) { amount = 0; return PVR_ERROR_NO_ERROR; }
  amount = m_recordingManager->GetRecordingsAmount(deleted);
  return PVR_ERROR_NO_ERROR;
}

PVR_ERROR CPVRUltimate::GetRecordings(bool deleted, kodi::addon::PVRRecordingsResultSet& results) {
  if (!IsReady()) return PVR_ERROR_SERVER_ERROR;
  m_recordingManager->GetRecordings(deleted, results);
  return PVR_ERROR_NO_ERROR;
}

PVR_ERROR CPVRUltimate::DeleteRecording(const kodi::addon::PVRRecording& recording) {
  if (!IsReady()) return PVR_ERROR_SERVER_ERROR;
  std::string recordingId = recording.GetRecordingId();

  auto buildApiUrl = [this](const std::string& endpoint) -> std::string {
    return this->BuildApiUrl(endpoint);
  };
  auto httpDelete = [this](const std::string& url) -> bool {
    return this->HttpDelete(url);
  };

  if (!m_recordingManager->DeleteRecording(recordingId, buildApiUrl, httpDelete)) {
    return PVR_ERROR_SERVER_ERROR;
  }

  return PVR_ERROR_NO_ERROR;
}

PVR_ERROR CPVRUltimate::GetRecordingStreamProperties(
    const kodi::addon::PVRRecording& recording,
    std::vector<kodi::addon::PVRStreamProperty>& properties) {

  if (!IsReady()) {
    kodi::Log(ADDON_LOG_WARNING, "GetRecordingStreamProperties called before ready");
    return PVR_ERROR_SERVER_ERROR;
  }

  std::string recordingId = recording.GetRecordingId();

  auto buildApiUrl = [this](const std::string& endpoint) -> std::string {
    return this->BuildApiUrl(endpoint);
  };
  auto httpGet = [this](const std::string& url) -> std::string {
    return this->HttpGet(url);
  };
  auto parseJson = [](const std::string& response, nlohmann::json& doc) -> bool {
    return Utils::ParseJsonResponse(response, doc);
  };
  auto httpGetWithHeaders = [this](const std::string& url, std::string& response,
                                    std::string& drmConfigs, std::string& headers) -> bool {
    return this->HttpGetWithHeaders(url, response, drmConfigs, headers);
  };

  std::string drmConfigsBase64, streamHeadersBase64;
  bool result = m_recordingManager->GetRecordingStreamProperties(recordingId, properties,
                                                                  buildApiUrl, httpGet, parseJson,
                                                                  httpGetWithHeaders,
                                                                  m_supportsPiggyback.load(),
                                                                  drmConfigsBase64,
                                                                  streamHeadersBase64);

  if (!result) return PVR_ERROR_SERVER_ERROR;

  // Apply DRM properties. drmConfigsBase64 comes from the manifest response
  // when piggyback is supported (previously discarded here - every
  // DRM-protected recording silently fell through to a second, separate
  // /drm lookup that does not carry the catchup-scoped auth context the
  // piggybacked response does). Recordings are DRM-looked-up via the
  // /recordings/ endpoint (not /channels/) as a fallback only, since
  // rec->uniqueId is a recording id, not a channel id.
  if (auto* rec = m_recordingManager->FindRecording(recordingId)) {
    ApplyDRMProperties(properties, rec->provider, rec->uniqueId, true, drmConfigsBase64, /*isRecording=*/true);
  }
  ApplyStreamHeaders(properties, streamHeadersBase64);

  return PVR_ERROR_NO_ERROR;
}

PVR_ERROR CPVRUltimate::GetRecordingEdl(const kodi::addon::PVRRecording& recording,
                                       std::vector<kodi::addon::PVREDLEntry>& edl) {
  return PVR_ERROR_NOT_IMPLEMENTED;
}

// ============================================================================
// Timer Methods
// ============================================================================

PVR_ERROR CPVRUltimate::GetTimerTypes(std::vector<kodi::addon::PVRTimerType>& types) {
  if (!IsReady()) return PVR_ERROR_NO_ERROR;
  m_timerManager->GetTimerTypes(types);
  return PVR_ERROR_NO_ERROR;
}

PVR_ERROR CPVRUltimate::GetTimersAmount(int& amount) {
  if (!IsReady()) { amount = 0; return PVR_ERROR_NO_ERROR; }
  amount = m_timerManager->GetTimersAmount();
  return PVR_ERROR_NO_ERROR;
}

PVR_ERROR CPVRUltimate::GetTimers(kodi::addon::PVRTimersResultSet& results) {
  if (!IsReady()) return PVR_ERROR_SERVER_ERROR;
  m_timerManager->GetTimers(results);
  return PVR_ERROR_NO_ERROR;
}

PVR_ERROR CPVRUltimate::AddTimer(const kodi::addon::PVRTimer& timer) {
  if (!IsReady()) return PVR_ERROR_SERVER_ERROR;
  auto buildApiUrl = [this](const std::string& endpoint) -> std::string {
    return this->BuildApiUrl(endpoint);
  };
  auto httpPost = [this](const std::string& url, const std::string& body) -> bool {
    return this->HttpPost(url, body);
  };
  auto loadTimers = [this]() {
    auto httpGet = [this](const std::string& endpoint) -> std::string {
      return this->HttpGet(this->BuildApiUrl(endpoint));
    };
    auto parseJson = [](const std::string& response, nlohmann::json& doc) -> bool {
      return Utils::ParseJsonResponse(response, doc);
    };
    const auto& providers = m_providerManager->GetProviders();
    m_timerManager->LoadTimers(providers, httpGet, parseJson);
  };

  if (!m_timerManager->AddTimer(timer, m_providerManager->GetProviders(),
                                m_channelManager->GetLookup(),
                                buildApiUrl, httpPost, loadTimers)) {
    return PVR_ERROR_SERVER_ERROR;
  }

  return PVR_ERROR_NO_ERROR;
}

PVR_ERROR CPVRUltimate::DeleteTimer(const kodi::addon::PVRTimer& timer, bool forceDelete) {
  if (!IsReady()) return PVR_ERROR_SERVER_ERROR;

  auto buildApiUrl = [this](const std::string& endpoint) -> std::string {
    return this->BuildApiUrl(endpoint);
  };
  auto httpDelete = [this](const std::string& url) -> bool {
    return this->HttpDelete(url);
  };
  auto loadTimers = [this]() {
    auto httpGet = [this](const std::string& endpoint) -> std::string {
      return this->HttpGet(this->BuildApiUrl(endpoint));
    };
    auto parseJson = [](const std::string& response, nlohmann::json& doc) -> bool {
      return Utils::ParseJsonResponse(response, doc);
    };
    const auto& providers = m_providerManager->GetProviders();
    m_timerManager->LoadTimers(providers, httpGet, parseJson);
  };

  if (!m_timerManager->DeleteTimer(timer, forceDelete, buildApiUrl, httpDelete, loadTimers)) {
    return PVR_ERROR_SERVER_ERROR;
  }

  return PVR_ERROR_NO_ERROR;
}

PVR_ERROR CPVRUltimate::UpdateTimer(const kodi::addon::PVRTimer& timer) {
  if (!IsReady()) return PVR_ERROR_SERVER_ERROR;
  auto buildApiUrl = [this](const std::string& endpoint) -> std::string {
    return this->BuildApiUrl(endpoint);
  };
  auto httpPut = [this](const std::string& url, const std::string& body) -> bool {
    return this->HttpPut(url, body);
  };
  auto loadTimers = [this]() {
    auto httpGet = [this](const std::string& endpoint) -> std::string {
      return this->HttpGet(this->BuildApiUrl(endpoint));
    };
    auto parseJson = [](const std::string& response, nlohmann::json& doc) -> bool {
      return Utils::ParseJsonResponse(response, doc);
    };
    const auto& providers = m_providerManager->GetProviders();
    m_timerManager->LoadTimers(providers, httpGet, parseJson);
  };

  if (!m_timerManager->UpdateTimer(timer, buildApiUrl, httpPut, loadTimers)) {
    return PVR_ERROR_SERVER_ERROR;
  }

  return PVR_ERROR_NO_ERROR;
}

PVR_ERROR CPVRUltimate::GetSignalStatus(int channelUid, kodi::addon::PVRSignalStatus& signalStatus) {
  signalStatus.SetAdapterName("Ultimate PVR");
  signalStatus.SetAdapterStatus(m_backendAvailable.load() ? "Connected" : "Disconnected");
  return PVR_ERROR_NO_ERROR;
}

ADDONCREATOR(CPVRUltimate)

// ============================================================================
// Provider selection dialog (client-side sub-selection, backend untouched)
// ============================================================================

namespace {
// Providers the backend offers (selectable), as dialog rows.
std::vector<CProviderSelectDialog::Entry> BuildSelectionEntries(const std::vector<UltimateProvider>& providers) {
  std::vector<CProviderSelectDialog::Entry> entries;
  for (const auto& p : providers) {
    if (!p.backendEnabled) continue;
    CProviderSelectDialog::Entry e;
    e.name = p.name;
    e.label = p.label.empty() ? p.name : p.label;
    e.country = p.country;
    e.logo = p.logo;
    e.state = p.channelState;
    e.enabled = p.enabled;
    entries.push_back(std::move(e));
  }
  return entries;
}

// Rows shown in the dialog take the user's choice; providers not shown (currently off on
// the backend) keep their previous local state.
std::set<std::string> MergeSelection(std::set<std::string> disabled,
                                     const std::map<std::string, bool>& result) {
  for (const auto& [name, enabled] : result) {
    if (enabled) disabled.erase(name);
    else disabled.insert(name);
  }
  return disabled;
}
}  // namespace

PVR_ERROR CPVRUltimate::CallSettingsMenuHook(const kodi::addon::PVRMenuhook& menuhook) {
  if (menuhook.GetHookId() == 1) ShowProviderSelection();
  return PVR_ERROR_NO_ERROR;
}

void CPVRUltimate::ShowProviderSelection() {
  if (!IsReady()) {
    kodi::QueueNotification(QUEUE_WARNING, "PVR Ultimate",
                            kodi::addon::GetLocalizedString(30915, "Backend not ready yet"));
    return;
  }
  if (m_providerDialogOpen.exchange(true)) return;  // already open
  struct Reset { std::atomic<bool>& f; ~Reset() { f = false; } } reset{m_providerDialogOpen};

  auto httpGet = [this](const std::string& endpoint) -> std::string {
    return this->HttpGet(this->BuildApiUrl(endpoint));
  };
  auto parseJson = [](const std::string& response, nlohmann::json& doc) -> bool {
    return Utils::ParseJsonResponse(response, doc);
  };
  // Fresh list from the backend so new/removed providers and states are current.
  if (!m_providerManager->LoadProviders(httpGet, parseJson)) {
    kodi::QueueNotification(QUEUE_WARNING, "PVR Ultimate",
                            kodi::addon::GetLocalizedString(30921, "Could not load providers from the backend"));
    return;
  }
  const std::vector<UltimateProvider> providers = m_providerManager->GetProvidersCopy();
  const std::set<std::string> oldDisabled = m_providerManager->GetLocallyDisabled();

  // Only what the backend offers is selectable.
  std::vector<CProviderSelectDialog::Entry> entries = BuildSelectionEntries(providers);
  if (entries.empty()) {
    kodi::QueueNotification(QUEUE_INFO, "PVR Ultimate",
                            kodi::addon::GetLocalizedString(30922, "No providers available"));
    return;
  }

  CProviderSelectDialog dialog(std::move(entries));
  if (dialog.Run() != CProviderSelectDialog::Outcome::Applied) return;

  const std::set<std::string> newDisabled = MergeSelection(oldDisabled, dialog.Result());
  if (newDisabled == oldDisabled) {
    kodi::QueueNotification(QUEUE_INFO, "PVR Ultimate", kodi::addon::GetLocalizedString(30918, "No changes"));
    return;
  }

  if (!m_providerManager->SetLocallyDisabled(newDisabled)) {
    kodi::QueueNotification(QUEUE_WARNING, "PVR Ultimate",
                            kodi::addon::GetLocalizedString(30917, "Selection could not be saved permanently"));
  }
  kodi::QueueNotification(QUEUE_INFO, "PVR Ultimate", kodi::addon::GetLocalizedString(30916, "Providers updated"));
  ReloadAfterProviderChange();
}

void CPVRUltimate::ReloadAfterProviderChange() {
  // Make sure no background retry loop is still iterating providers while we swap them.
  EnsureInitThreadStopped();
  if (m_initThread.joinable()) m_initThread.join();
  m_stopInit = false;

  auto httpGet = [this](const std::string& endpoint) -> std::string {
    return this->HttpGet(this->BuildApiUrl(endpoint));
  };
  auto parseJson = [](const std::string& response, nlohmann::json& doc) -> bool {
    return Utils::ParseJsonResponse(response, doc);
  };

  // Re-applies the local selection on top of the backend's provider list.
  if (!m_providerManager->LoadProviders(httpGet, parseJson)) {
    kodi::Log(ADDON_LOG_ERROR, "Provider reload failed after selection change");
    return;
  }
  // Newly selected providers may still be warming up their channel lists. Shorter than
  // the startup wait (60s) because the user just confirmed a dialog; providers that are
  // still not ready afterwards are handed to the retry loop below, which fills them in
  // in the background.
  WaitForBackendWarmup(httpGet, parseJson, 30000);

  const std::vector<UltimateProvider> providers = m_providerManager->GetProvidersCopy();
  std::vector<std::string> failedChannels;
  m_channelManager->LoadChannels(providers, httpGet, parseJson, &failedChannels);
  m_recordingManager->LoadRecordings(providers, httpGet, parseJson);
  m_timerManager->LoadTimers(providers, httpGet, parseJson);

  TriggerProvidersUpdate();
  TriggerChannelUpdate();
  TriggerChannelGroupsUpdate();
  TriggerRecordingUpdate();
  TriggerTimerUpdate();

  // Providers without usable channels yet: hand them to the usual retry loop.
  if (!failedChannels.empty() || !m_channelManager->IsComplete()) {
    m_initThread = std::thread([this, failedChannels]() mutable {
      m_stopInit = false;
      m_initRunning = true;
      RetryIncompleteChannels(std::move(failedChannels));
      m_initRunning = false;
      m_initCv.notify_all();
    });
  }
}

// ============================================================================
// First start: ask which providers to use before loading anything
// ============================================================================

void CPVRUltimate::WaitForGuiReady(int maxMs) {
  // Kodi offers addons no "GUI is ready" signal. Heuristic: wait until the splash /
  // startup animation is gone, then let the UI settle briefly. Bounded, so an odd skin
  // can never block initialisation for long.
  constexpr int kWindowInvalid = 9999, kWindowSplash = 12997, kWindowStartupAnim = 12999;
  for (int waited = 0; waited < maxMs; waited += 500) {
    const int id = kodi::gui::GetCurrentWindowId();
    if (id != 0 && id != kWindowInvalid && id != kWindowSplash && id != kWindowStartupAnim) break;
    if (!SleepInterruptible(500)) return;
  }
  SleepInterruptible(1500);
}

void CPVRUltimate::MaybeRunFirstStartSelection(
    const std::function<std::string(const std::string&)>& httpGet,
    const std::function<bool(const std::string&, nlohmann::json&)>& parseJson) {
  if (m_providerManager->HasLocalSelection()) return;

  std::vector<CProviderSelectDialog::Entry> entries =
      BuildSelectionEntries(m_providerManager->GetProvidersCopy());
  if (entries.size() < 2) return;  // nothing to choose between

  if (m_providerDialogOpen.exchange(true)) return;
  struct Reset { std::atomic<bool>& f; ~Reset() { f = false; } } reset{m_providerDialogOpen};

  WaitForGuiReady(30000);
  if (m_stopInit.load()) return;

  constexpr int kIdleTimeoutSec = 120;
  CProviderSelectDialog dialog(std::move(entries));  // every row starts enabled
  dialog.SetTitle(kodi::addon::GetLocalizedString(30928, "Welcome - choose your providers"));
  const auto outcome = dialog.Run(kIdleTimeoutSec, [this]() { return m_stopInit.load(); });

  switch (outcome) {
    case CProviderSelectDialog::Outcome::Applied: {
      const std::set<std::string> disabled = MergeSelection({}, dialog.Result());
      kodi::Log(ADDON_LOG_INFO, "First start: %zu provider(s) deselected", disabled.size());
      m_providerManager->SetLocallyDisabled(disabled);
      m_providerManager->LoadProviders(httpGet, parseJson);  // re-apply the filter
      break;
    }
    case CProviderSelectDialog::Outcome::Cancelled:
      // Keep all providers and remember it, so the question is not asked on every start.
      kodi::Log(ADDON_LOG_INFO, "First start: selection cancelled, using all providers");
      m_providerManager->SetLocallyDisabled({});
      kodi::QueueNotification(QUEUE_INFO, "PVR Ultimate",
                              kodi::addon::GetLocalizedString(30927, "All providers are active. You can change the selection later in the add-on settings."));
      break;
    case CProviderSelectDialog::Outcome::TimedOut:
      // Nobody answered (unattended device): continue with everything, ask again next start.
      kodi::Log(ADDON_LOG_INFO, "First start: no input within %d s, using all providers (will ask again)", kIdleTimeoutSec);
      break;
    case CProviderSelectDialog::Outcome::Aborted:
      break;
  }
}