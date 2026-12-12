#pragma once
#include <nlohmann/json.hpp>
#include <filesystem>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace kettle {
using Json = nlohmann::ordered_json;
using Path = std::filesystem::path;
struct Error : std::runtime_error { using std::runtime_error::runtime_error; };
std::wstring wide(std::string_view value);
std::string utf8(std::wstring_view value);
std::string trim(std::string_view value);
std::string lower(std::string_view value);
std::string text(const Json& record, std::string_view key, std::string fallback = {});
void validate_accounts(const Json& value);
void validate_account(std::string_view name, const Json& record);
Json parse_json(std::string_view bytes);
Json read_json(const Path& path);
void atomic_write(const Path& path, std::string_view bytes);
void write_json(const Path& path, const Json& value);
Json merge_profile(const Json& account, const Json& observations);
Json metadata(const Json& accounts);
Json metadata_record(const Json& record);
enum class Category { Cs2Owned, NoCs2, Banned, CommunityBanned, Unknown };
Category category(const Json& record);
std::string_view category_name(Category value);
struct Row { bool group = false; std::string id, label; Category category = Category::Unknown; };
struct Projection { std::vector<Row> rows; size_t matches = 0; };
Projection project(const Json& accounts, std::string_view query, const std::map<Category, bool>& expanded);
struct AddedAccount { std::string username; Json record; };
AddedAccount parse_added_account(std::string_view input);
std::string steamid3(std::string_view id);
std::string crc_key(std::string_view username);
std::string config_account(std::string content, std::string_view username, std::string_view id);
std::string login_users(std::string content, std::string_view username, std::string_view id, std::string_view persona, std::string_view timestamp);
std::string connect_cache(std::string content, std::string_view crc, std::string_view encrypted);
std::string new_local_vdf(std::string_view crc, std::string_view encrypted);
std::string local_config_vdf(std::string_view id);
std::vector<std::string> parse_command(std::string_view input);
}
