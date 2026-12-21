#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace Smash4Persistence
{
    struct SavedCssPick
    {
        uint8_t fighterId = 0xFF;
        uint8_t costumeId = 0;
        uint8_t slotColor = 0;
    };

    // Stored under <onlineDir>/<uid_or_local>/css-picks.json
    bool LoadCssPick(const std::string& onlineDir, const std::string& uid, SavedCssPick& out);
    bool SaveCssPick(const std::string& onlineDir, const std::string& uid, const SavedCssPick& pick);

    // Fallback direct-codes.json persistence (matching Slippi/BrawlOnline format: [{"connectCode":..., "lastPlayed":...}])
    std::vector<std::string> LoadDirectCodes(const std::string& onlineDir, const std::string& uid);
    bool SaveDirectCodes(const std::string& onlineDir, const std::string& uid, const std::vector<std::string>& codes);
} // namespace Smash4Persistence
