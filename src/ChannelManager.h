#pragma once

#include "Models.h"
#include <kodi/addon-instance/PVR.h>
#include <vector>
#include <map>
#include <unordered_map>
#include <shared_mutex>
#include <atomic>
#include <functional>
#include <string>
#include <nlohmann/json.hpp>

// Which resolution variants of a channel stay visible; values match settings.xml.
enum class ResolutionFilter { All = 0, Highest = 1, Lowest = 2 };

class ChannelManager {
public:
    static constexpr int PROVIDER_OFFSET_MULTIPLIER = 100000;

    ChannelManager() = default;

    bool LoadChannels(const std::vector<UltimateProvider>& providers,
                      const std::function<std::string(const std::string&)>& httpGet,
                      const std::function<bool(const std::string&, nlohmann::json&)>& parseJson,
                      std::vector<std::string>* failedProviders = nullptr);

    void SetResolutionFilter(ResolutionFilter filter) { m_resolutionFilter = filter; }

    int GetChannelsAmount() const;
    // Both return IsComplete(), read under the same lock as the data they deliver.
    bool GetChannels(bool radio, kodi::addon::PVRChannelsResultSet& results) const;
    bool GetGroupMembers(bool radio, const std::string& groupName,
                         kodi::addon::PVRChannelGroupMembersResultSet& results) const;
    // False while any enabled provider has neither fresh nor retained channels. Kodi must
    // then get an error, otherwise it deletes the missing channels and their settings.
    bool IsComplete() const;
    bool GetChannelInfo(int channelUid, std::string& provider, std::string& channelId, int& catchupHours) const;
    bool GetChannelByUid(int channelUid, UltimateChannel& channel) const;

    const std::vector<UltimateChannel>& GetChannels() const { return m_channels; }
    const std::map<int, ChannelLookupInfo>& GetLookup() const { return m_channelLookup; }

    void LockShared() const { m_dataMutex.lock_shared(); }
    void UnlockShared() const { m_dataMutex.unlock_shared(); }
    void LockUnique() const { m_dataMutex.lock(); }
    void UnlockUnique() const { m_dataMutex.unlock(); }

private:
    // Derives the Kodi iUniqueId of a channel. Backends that send UniqueChannelNumber get
    // providerOffset + that number; all others keep the legacy value (the display number
    // with provider offset). Result is unique within the provider's block.
    static int ComputeChannelUid(int providerOffset, int legacyUid, int uniqueChannelNumber);

    static bool LoadChannelsForProvider(const std::string& provider, int providerUniqueId, int providerIndex,
                                        const std::function<std::string(const std::string&)>& httpGet,
                                        const std::function<bool(const std::string&, nlohmann::json&)>& parseJson,
                                        std::vector<UltimateChannel>& outChannels,
                                        std::map<int, ChannelLookupInfo>& outLookup);

    void HideQualityVariants();

    std::vector<UltimateChannel> m_channels;
    std::map<int, ChannelLookupInfo> m_channelLookup;  // keyed by channel uid
    std::unordered_map<int, size_t> m_channelIndex;  // channel uid -> index into m_channels, O(1) GetChannelByUid
    bool m_complete = false;
    mutable std::shared_mutex m_dataMutex;
    std::atomic<ResolutionFilter> m_resolutionFilter{ResolutionFilter::All};
};