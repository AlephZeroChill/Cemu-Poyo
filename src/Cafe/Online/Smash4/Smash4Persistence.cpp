#include "Cafe/Online/Smash4/Smash4Persistence.h"

#include <picojson.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <unordered_set>
#include <utility>

namespace Smash4Persistence
{
    namespace
    {
        constexpr std::uintmax_t kMaxFileBytes = 4u * 1024u * 1024u;

        std::string SanitizeUid(const std::string& uid)
        {
            std::string out;
            out.reserve(uid.size());
            for (const unsigned char ch : uid)
            {
                if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                    (ch >= '0' && ch <= '9') || ch == '-' || ch == '_')
                {
                    out.push_back(static_cast<char>(ch));
                }
            }
            return out.empty() ? std::string("local") : out;
        }

        std::string NormalizeCode(const std::string& code)
        {
            std::string out;
            out.reserve(code.size());
            for (size_t i = 0; i < code.size(); ++i)
            {
                const uint8_t c = static_cast<uint8_t>(code[i]);
                // Full-width ASCII forms (U+FF01..U+FF5E, UTF-8 EF BC 81 .. EF BD 9E) -> ASCII.
                if (c == 0xEF && i + 2 < code.size())
                {
                    const uint32_t cp = ((static_cast<uint32_t>(c) & 0x0Fu) << 12) |
                                        ((static_cast<uint32_t>(static_cast<uint8_t>(code[i + 1])) & 0x3Fu) << 6) |
                                        (static_cast<uint32_t>(static_cast<uint8_t>(code[i + 2])) & 0x3Fu);
                    if (cp >= 0xFF01u && cp <= 0xFF5Eu)
                    {
                        out.push_back(static_cast<char>(cp - 0xFF01u + 0x21u));
                        i += 2;
                        continue;
                    }
                }
                if (c >= 0x80u || c <= static_cast<uint8_t>(' '))
                    continue;
                out.push_back(static_cast<char>((c >= 'a' && c <= 'z') ? (c - 'a' + 'A') : c));
            }
            return out;
        }

        std::filesystem::path FilePathFor(const std::string& onlineDir, const std::string& uid,
                                          const char* fileName)
        {
            if (onlineDir.empty())
                return {};
            return std::filesystem::path(onlineDir) / SanitizeUid(uid) / fileName;
        }

        bool ReadFileToString(const std::filesystem::path& path, std::string& out)
        {
            out.clear();
            if (path.empty())
                return false;
            std::error_code ec;
            if (!std::filesystem::is_regular_file(path, ec) || ec)
                return false;
            const auto sz = std::filesystem::file_size(path, ec);
            if (ec || sz > kMaxFileBytes)
                return false;
            std::ifstream ifs(path, std::ios::binary);
            if (!ifs.is_open())
                return false;
            out.resize(static_cast<size_t>(sz));
            if (sz > 0)
            {
                ifs.read(out.data(), static_cast<std::streamsize>(sz));
                if (!ifs.good())
                    return false;
            }
            return true;
        }

        bool WriteFileAtomic(const std::filesystem::path& path, const std::string& content)
        {
            if (path.empty())
                return false;
            std::error_code ec;
            const auto parent = path.parent_path();
            if (!parent.empty())
            {
                std::filesystem::create_directories(parent, ec);
                if (ec)
                    return false;
            }

            std::filesystem::path tmpPath = path;
            tmpPath += ".tmp";

            {
                std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
                if (!ofs.is_open())
                    return false;
                if (!content.empty())
                    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
                ofs.flush();
                if (!ofs.good())
                {
                    ofs.close();
                    std::error_code rmEc;
                    std::filesystem::remove(tmpPath, rmEc);
                    return false;
                }
                ofs.close();
                if (ofs.fail())
                {
                    std::error_code rmEc;
                    std::filesystem::remove(tmpPath, rmEc);
                    return false;
                }
            }

            std::filesystem::rename(tmpPath, path, ec);
            if (ec)
            {
                std::error_code rmEc;
                std::filesystem::remove(tmpPath, rmEc);
                return false;
            }
            return true;
        }

        bool ParseByteField(const picojson::object& obj, const char* key, bool required, uint8_t& out)
        {
            const auto it = obj.find(key);
            if (it == obj.end())
                return !required;
            if (!it->second.is<double>())
                return false;
            const double val = it->second.get<double>();
            if (!std::isfinite(val) || std::floor(val) != val || val < 0.0 || val > 255.0)
                return false;
            out = static_cast<uint8_t>(val);
            return true;
        }
    } // namespace

    bool LoadCssPick(const std::string& onlineDir, const std::string& uid, SavedCssPick& out)
    {
        try
        {
            const auto path = FilePathFor(onlineDir, uid, "css-picks.json");
            std::string contents;
            if (!ReadFileToString(path, contents))
                return false;

            picojson::value root;
            if (!picojson::parse(root, contents).empty() || !root.is<picojson::object>())
                return false;

            const auto& obj = root.get<picojson::object>();
            SavedCssPick parsed{};
            if (!ParseByteField(obj, "fighterId", true, parsed.fighterId))
                return false;
            if (!ParseByteField(obj, "costumeId", false, parsed.costumeId))
                return false;
            if (!ParseByteField(obj, "slotColor", false, parsed.slotColor))
                return false;

            out = parsed;
            return true;
        }
        catch (...)
        {
            return false;
        }
    }

    bool SaveCssPick(const std::string& onlineDir, const std::string& uid, const SavedCssPick& pick)
    {
        try
        {
            const auto path = FilePathFor(onlineDir, uid, "css-picks.json");
            if (path.empty())
                return false;

            picojson::object obj;
            obj["fighterId"] = picojson::value(static_cast<double>(pick.fighterId));
            obj["costumeId"] = picojson::value(static_cast<double>(pick.costumeId));
            obj["slotColor"] = picojson::value(static_cast<double>(pick.slotColor));
            return WriteFileAtomic(path, picojson::value(obj).serialize());
        }
        catch (...)
        {
            return false;
        }
    }

    std::vector<std::string> LoadDirectCodes(const std::string& onlineDir, const std::string& uid)
    {
        try
        {
            const auto path = FilePathFor(onlineDir, uid, "direct-codes.json");
            std::string contents;
            if (!ReadFileToString(path, contents))
                return {};

            picojson::value root;
            if (!picojson::parse(root, contents).empty() || !root.is<picojson::array>())
                return {};

            struct Entry
            {
                std::string code;
                int64_t lastPlayed = 0;
            };
            std::vector<Entry> entries;
            for (const auto& item : root.get<picojson::array>())
            {
                if (!item.is<picojson::object>())
                    continue;
                const auto& o = item.get<picojson::object>();
                auto field = [&o](const char* a, const char* b) -> const picojson::value* {
                    if (auto it = o.find(a); it != o.end())
                        return &it->second;
                    if (auto it = o.find(b); it != o.end())
                        return &it->second;
                    return nullptr;
                };
                const picojson::value* codeVal = field("connectCode", "connect_code");
                const picojson::value* timeVal = field("lastPlayed", "last_played");
                if (!codeVal || !codeVal->is<std::string>())
                    continue;
                Entry e;
                e.code = NormalizeCode(codeVal->get<std::string>());
                if (e.code.empty())
                    continue;
                if (timeVal && timeVal->is<double>() && std::isfinite(timeVal->get<double>()))
                    e.lastPlayed = static_cast<int64_t>(timeVal->get<double>());
                entries.push_back(std::move(e));
            }

            std::stable_sort(entries.begin(), entries.end(),
                             [](const Entry& a, const Entry& b) { return a.lastPlayed > b.lastPlayed; });

            std::vector<std::string> out;
            std::unordered_set<std::string> seen;
            out.reserve(entries.size());
            for (auto& e : entries)
            {
                if (seen.insert(e.code).second)
                    out.push_back(std::move(e.code));
            }
            return out;
        }
        catch (...)
        {
            return {};
        }
    }

    bool SaveDirectCodes(const std::string& onlineDir, const std::string& uid,
                         const std::vector<std::string>& codes)
    {
        try
        {
            const auto path = FilePathFor(onlineDir, uid, "direct-codes.json");
            if (path.empty())
                return false;

            const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                                    std::chrono::system_clock::now().time_since_epoch())
                                    .count();

            picojson::array arr;
            std::unordered_set<std::string> seen;
            int64_t offset = 0;
            for (const auto& raw : codes)
            {
                std::string code = NormalizeCode(raw);
                if (code.empty() || !seen.insert(code).second)
                    continue;
                picojson::object o;
                o["connectCode"] = picojson::value(std::move(code));
                o["lastPlayed"] = picojson::value(static_cast<double>(now - offset));
                arr.emplace_back(std::move(o));
                ++offset;
            }
            return WriteFileAtomic(path, picojson::value(arr).serialize());
        }
        catch (...)
        {
            return false;
        }
    }
} // namespace Smash4Persistence
