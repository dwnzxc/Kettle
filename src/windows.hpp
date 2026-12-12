#pragma once
#include "accounts.hpp"
#include <Windows.h>
#include <stop_token>

namespace kettle {
inline constexpr size_t DocumentLimit = 16 * 1024 * 1024;
Path executable_directory();
Path default_data_directory();
std::string clipboard_text();
void set_clipboard(std::string_view value);
void open_url(std::string_view url);
std::string dpapi_encrypt(std::string_view value, std::string_view entropy = {}, bool steam_format = false);
std::string dpapi_decrypt(std::string_view value, std::string_view entropy = {});
std::string hex(std::string_view value);
std::string unbase64url(std::string_view value);
std::string read_file(const Path& path, size_t limit = DocumentLimit);
void write_file(const Path& path, std::string_view value);
void switch_steam_account(const std::string& username, const Json& account, bool auto_launch);
class Store {
    Path directory_;
    HANDLE lock_ = INVALID_HANDLE_VALUE;
public:
    explicit Store(Path directory);
    ~Store();
    Store(const Store&) = delete;
    Store& operator=(const Store&) = delete;
    Json load() const;
    void save(const Json& accounts, const Json& settings) const;
    const Path& directory() const { return directory_; }
};
}
