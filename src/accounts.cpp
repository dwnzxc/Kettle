#include "accounts.hpp"
#include "windows.hpp"
#include <Windows.h>
#include <shellapi.h>
#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <fstream>
#include <limits>
#include <sstream>

namespace kettle {
std::wstring wide(std::string_view value) {
    if (value.empty()) return {};
    if (value.size() > INT_MAX) throw Error("Text is too large.");
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0);
    if (!count) throw Error("Invalid UTF-8 text.");
    std::wstring result(static_cast<size_t>(count), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), result.data(), count);
    return result;
}
std::string utf8(std::wstring_view value) {
    if (value.empty()) return {};
    if (value.size() > INT_MAX) throw Error("Text is too large.");
    const int count = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (!count) throw Error("Invalid Unicode text.");
    std::string result(static_cast<size_t>(count), '\0');
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), result.data(), count, nullptr, nullptr);
    return result;
}
std::string trim(std::string_view value) {
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) value.remove_prefix(1);
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) value.remove_suffix(1);
    return std::string(value);
}
std::string lower(std::string_view value) {
    if (value.size() > INT_MAX) throw Error("Text is too large.");
    if (std::all_of(value.begin(),value.end(),[](unsigned char c) { return c < 0x80; })) {
        std::string output(value);
        for (char& c : output) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
        return output;
    }
    const auto input = wide(value);
    if (input.empty()) return {};
    const int count = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, input.data(), static_cast<int>(input.size()), nullptr, 0, nullptr, nullptr, 0);
    if (!count) throw Error("Cannot normalize account text.");
    std::wstring output(static_cast<size_t>(count), L'\0');
    LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, input.data(), static_cast<int>(input.size()), output.data(), count, nullptr, nullptr, 0);
    return utf8(output);
}
std::string text(const Json& record, std::string_view key, std::string fallback) {
    auto found = record.find(key);
    return found != record.end() && found->is_string() ? found->get<std::string>() : std::move(fallback);
}
Json parse_json(std::string_view bytes) {
    try { return Json::parse(bytes); }
    catch (const Json::exception&) { throw Error("Invalid JSON document."); }
}
Json read_json(const Path& path) { return parse_json(read_file(path)); }
void write_json(const Path& path, const Json& value) { atomic_write(path, value.dump(2)); }
void validate_accounts(const Json& value) {
    if (!value.is_object()) throw Error("Expected accounts keyed by username.");
    for (const auto& [name, record] : value.items()) validate_account(name,record);
}
void validate_account(std::string_view name, const Json& record) {
    if (std::all_of(name.begin(),name.end(),[](unsigned char c) { return std::isspace(c) != 0; }) || !record.is_object()) throw Error("Each account needs a username and an object record.");
    for (const auto* key : {"persona_name", "steamid", "jwt", "avatar_path", "avatar_url", "launch_options", "profile_visibility"})
        if (const auto field = record.find(key); field != record.end() && !field->is_null() && !field->is_string()) throw Error(std::string("Account field must be text: ") + key);
    for (const auto* key : {"owns_cs2", "vac_banned", "community_banned"})
        if (const auto field = record.find(key); field != record.end() && !field->is_null() && !field->is_boolean()) throw Error(std::string("Account field must be boolean: ") + key);
    for (const auto* key : {"level", "game_ban_count"})
        if (const auto field = record.find(key); field != record.end() && !field->is_null() && !field->is_number()) throw Error(std::string("Account field must be numeric: ") + key);
    if (const auto field = record.find("options"); field != record.end()) {
        const auto& options = *field;
        if (!options.is_object()) throw Error("Account options must be an object.");
        for (const auto* key : {"whitelist", "launch_override", "presence_override"})
            if (const auto option = options.find(key); option != options.end() && !option->is_boolean()) throw Error("Account options must be boolean.");
    }
}
Json merge_profile(const Json& account, const Json& observations) {
    Json result = account;
    constexpr std::array local{"jwt", "steamid", "options", "secrets", "notes", "launch_options"};
    for (const auto& [key, value] : observations.items())
        if (std::find(local.begin(), local.end(), key) == local.end() && (!value.is_null() || key == "currently_playing")) result[key] = value;
    return result;
}
Json metadata(const Json& accounts) {
    Json result = Json::object();
    auto& output = result.get_ref<Json::object_t&>(); output.reserve(accounts.size());
    // Object IDs (and array indices) are unique. Append in source order without
    // ordered_map's repeated linear search for a key that cannot already exist.
    for (const auto& [id, record] : accounts.items()) {
        output.emplace_back(id,metadata_record(record));
    }
    return result;
}
Json metadata_record(const Json& record) {
    static constexpr std::array fields{"steamid", "persona_name", "avatar_url", "profile_state", "profile_visibility", "owns_cs2", "level", "vac_banned", "vac_ban_count", "game_ban_count", "community_banned", "last_refreshed"};
    std::array<const Json*,fields.size()> values{}; size_t count = 0;
    for (size_t i = 0; i < fields.size(); ++i) {
        const auto found = record.find(fields[i]);
        if (found != record.end()) { values[i] = &*found; ++count; }
    }
    Json result = Json::object(); auto& output = result.get_ref<Json::object_t&>(); output.reserve(count);
    for (size_t i = 0; i < fields.size(); ++i) if (values[i]) output.emplace_back(fields[i],*values[i]);
    return result;
}
Category category(const Json& record) {
    const auto flag = [&](const char* key) { const auto field = record.find(key); return field != record.end() && field->is_boolean() && field->get<bool>(); };
    if (flag("vac_banned")) return Category::Banned;
    const auto bans = record.find("game_ban_count");
    if (bans != record.end() && bans->is_number() && bans->get<double>() > 0) return Category::Banned;
    if (flag("community_banned")) return Category::CommunityBanned;
    const auto ownership = record.find("owns_cs2");
    if (ownership != record.end() && ownership->is_boolean()) return ownership->get<bool>() ? Category::Cs2Owned : Category::NoCs2;
    return Category::Unknown;
}
std::string_view category_name(Category value) {
    switch (value) {
    case Category::Cs2Owned: return "CS2 owned";
    case Category::NoCs2: return "No CS2";
    case Category::Banned: return "VAC / game banned";
    case Category::CommunityBanned: return "Community banned";
    default: return "Accounts";
    }
}
Projection project(const Json& accounts, std::string_view query, const std::map<Category, bool>& expanded) {
    // Source keys remain stable for this synchronous projection. Only visible
    // result rows need owned IDs; collapsed groups never copy them.
    struct Entry { std::string_view id; std::string name, folded; };
    static_assert(static_cast<size_t>(Category::Unknown) == 4);
    std::array<std::vector<Entry>,5> groups;
    const auto filter = lower(query);
    Projection output;
    for (const auto& [id, record] : accounts.items()) {
        auto name = text(record, "persona_name");
        if (name.empty()) name = id;
        auto folded = lower(name);
        if (!filter.empty() && folded.find(filter) == std::string::npos && lower(id).find(filter) == std::string::npos) continue;
        groups[static_cast<size_t>(category(record))].push_back({id, std::move(name), std::move(folded)});
        ++output.matches;
    }
    size_t visible = 0;
    std::array<bool,5> opened_groups{};
    for (size_t i = 0; i < groups.size(); ++i) if (!groups[i].empty()) {
        const auto found = expanded.find(static_cast<Category>(i));
        opened_groups[i] = found == expanded.end() || found->second;
        visible += 1 + (opened_groups[i] ? groups[i].size() : 0);
    }
    output.rows.reserve(visible);
    for (size_t i = 0; i < groups.size(); ++i) {
        auto& entries = groups[i]; if (entries.empty()) continue;
        const auto group = static_cast<Category>(i);
        const bool opened = opened_groups[i];
        output.rows.push_back({true, std::string(category_name(group)), std::string(category_name(group)) + (opened ? "" : "  +"), group});
        if (!opened) continue;
        std::stable_sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.folded < b.folded; });
        for (auto& entry : entries) output.rows.push_back({false, std::string(entry.id), std::move(entry.name), group});
    }
    return output;
}
AddedAccount parse_added_account(std::string_view input) {
    const auto cleaned = trim(input);
    const auto first = cleaned.find("----");
    if (first == std::string::npos) throw Error("Clipboard missing username or token. Format: User----Token");
    const auto second = cleaned.find("----", first + 4);
    const auto username = cleaned.substr(0, first);
    const auto token = cleaned.substr(first + 4, second == std::string::npos ? second : second - first - 4);
    const auto dot1 = token.find('.');
    const auto dot2 = dot1 == std::string::npos ? dot1 : token.find('.', dot1 + 1);
    if (dot1 == std::string::npos || dot2 == std::string::npos || token.find('.', dot2 + 1) != std::string::npos) throw Error("Invalid JWT format");
    Json payload;
    try { payload = parse_json(unbase64url(std::string_view(token).substr(dot1 + 1, dot2 - dot1 - 1))); }
    catch (const std::exception&) { throw Error("Failed to decode JWT payload"); }
    if (!payload.contains("sub")) throw Error("Failed to decode JWT payload");
    const auto id = payload["sub"].is_string() ? payload["sub"].get<std::string>() : payload["sub"].dump();
    Json record{{"jwt", token}, {"steamid", id}, {"persona_name", username}};
    validate_account(username,record);
    return {username, std::move(record)};
}
std::string steamid3(std::string_view id) {
    uint64_t value = 0;
    const auto result = std::from_chars(id.data(), id.data() + id.size(), value);
    if (result.ec != std::errc{} || result.ptr != id.data() + id.size() || value < 76561197960265728ULL) throw Error("SteamID64 too small or invalid");
    return std::to_string(value - 76561197960265728ULL);
}
std::string crc_key(std::string_view name) {
    uint32_t crc = 0xffffffff;
    for (unsigned char byte : name) {
        crc ^= byte;
        for (int i = 0; i < 8; ++i) crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1U)));
    }
    crc ^= 0xffffffff;
    char buffer[9]{};
    const auto end = std::to_chars(buffer, buffer + 8, crc, 16).ptr;
    return crc == 0 ? "01" : std::string(buffer, end) + "1";
}
static void replace_all(std::string& value, std::string_view from, std::string_view to) {
    size_t position = 0;
    while ((position = value.find(from, position)) != std::string::npos) { value.replace(position, from.size(), to); position += to.size(); }
}
std::string config_account(std::string content, std::string_view user, std::string_view id) {
    if (content.find("\"SteamID\"\t\t\"" + std::string(id) + "\"") != std::string::npos) return content;
    auto position = content.rfind("\"Accounts\"");
    if (position == std::string::npos || (position = content.find('{', position)) == std::string::npos) throw Error("Accounts block not found");
    content.insert(position + 1, "\n\t\t\t\t\t\"" + std::string(user) + "\"\n\t\t\t\t\t{\n\t\t\t\t\t\t\"SteamID\"\t\t\"" + std::string(id) + "\"\n\t\t\t\t\t}\n");
    return content;
}
std::string login_users(std::string content, std::string_view user, std::string_view id, std::string_view persona, std::string_view timestamp) {
    replace_all(content, "\"MostRecent\"\t\t\"1\"", "\"MostRecent\"\t\t\"0\"");
    if (content.find("\"" + std::string(id) + "\"") == std::string::npos) {
        const auto position = content.rfind('}');
        if (position == std::string::npos) throw Error("Invalid loginusers.vdf format");
        content.insert(position, "\n\t\"" + std::string(id) + "\"\n\t{\n\t\t\"AccountName\"\t\t\"" + std::string(user) + "\"\n\t\t\"PersonaName\"\t\t\"" + std::string(persona) + "\"\n\t\t\"RememberPassword\"\t\t\"1\"\n\t\t\"WantsOfflineMode\"\t\t\"0\"\n\t\t\"SkipOfflineModeWarning\"\t\t\"0\"\n\t\t\"AllowAutoLogin\"\t\t\"1\"\n\t\t\"MostRecent\"\t\t\"1\"\n\t\t\"Timestamp\"\t\t\"" + std::string(timestamp) + "\"\n\t}\n");
        return content;
    }
    std::istringstream stream(content);
    std::string line, output;
    while (std::getline(stream, line)) {
        output += line + "\n";
        if (line.find("\"" + std::string(id) + "\"") == std::string::npos) continue;
        while (std::getline(stream, line)) {
            if (line.find("\"AccountName\"") != std::string::npos) output += "\t\t\t\"AccountName\"\t\t\"" + std::string(user) + "\"\n";
            else if (line.find("\"PersonaName\"") != std::string::npos) output += "\t\t\t\"PersonaName\"\t\t\"" + std::string(persona) + "\"\n";
            else if (line.find("\"MostRecent\"") != std::string::npos) output += "\t\t\t\"MostRecent\"\t\t\"1\"\n";
            else if (line.find("\"Timestamp\"") != std::string::npos) output += "\t\t\t\"Timestamp\"\t\t\"" + std::string(timestamp) + "\"\n";
            else output += line + "\n";
            if (trim(line) == "}") break;
        }
    }
    return output;
}
std::string connect_cache(std::string content, std::string_view crc, std::string_view encrypted) {
    std::istringstream stream(content);
    std::string output, line;
    bool inside = false, replaced = false;
    int depth = 0;
    const std::string entry = "\t\t\t\t\t\"" + std::string(crc) + "\"\t\t\"" + std::string(encrypted) + "\"\n";
    while (std::getline(stream, line)) {
        const auto clean = trim(line);
        if (clean == "\"ConnectCache\"") { inside = true; depth = 0; output += line + "\n"; continue; }
        if (inside) {
            if (clean.starts_with('{')) ++depth;
            else if (clean.starts_with('}')) { --depth; if (depth == 0 && !replaced) { output += entry; replaced = true; } }
            if (clean.starts_with("\"" + std::string(crc) + "\"")) { output += entry; replaced = true; continue; }
        }
        output += line + "\n";
    }
    if (!replaced) throw Error("ConnectCache block not found");
    return output;
}
std::string new_local_vdf(std::string_view crc, std::string_view encrypted) {
    return "\"MachineUserConfigStore\"\n{\n\t\"Software\"\n\t{\n\t\t\"Valve\"\n\t\t{\n\t\t\t\"Steam\"\n\t\t\t{\n\t\t\t\t\"ConnectCache\"\n\t\t\t\t{\n\t\t\t\t\t\"" + std::string(crc) + "\"\t\t\"" + std::string(encrypted) + "\"\n\t\t\t\t}\n\t\t\t}\n\t\t}\n\t}\n}\n";
}
std::string local_config_vdf(std::string_view id) {
    return "\"UserLocalConfigStore\"\n{\n\t\"friends\"\n\t{\n\t\t\"SignIntoFriends\" \"1\"\n\t}\n\t\"WebStorage\"\n\t{\n\t\t\"FriendStoreLocalPrefs_" + steamid3(id) + "\" \"{\\\"ePersonaState\\\":7,\\\"strNonFriendsAllowedToMsg\\\":\\\"\\\"}\"\n\t}\n}\n";
}
std::vector<std::string> parse_command(std::string_view input) {
    if (trim(input).empty()) return {};
    const auto command = L"kettle " + wide(input);
    int count = 0;
    auto** arguments = CommandLineToArgvW(command.c_str(), &count);
    if (!arguments) throw Error("Cannot parse command arguments.");
    std::vector<std::string> output;
    for (int i = 1; i < count; ++i) output.push_back(utf8(arguments[i]));
    LocalFree(arguments);
    return output;
}
}
