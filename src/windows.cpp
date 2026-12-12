#include "windows.hpp"
#include <ShlObj.h>
#include <shellapi.h>
#include <wincrypt.h>
#include <chrono>
#include <fstream>
#include <memory>
#include <sstream>
#include <thread>

namespace kettle {
namespace {
class Handle {
    HANDLE value_ = INVALID_HANDLE_VALUE;
public:
    explicit Handle(HANDLE value = INVALID_HANDLE_VALUE) : value_(value) {}
    ~Handle() { close(); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    HANDLE get() const { return value_; }
    void close() { if (value_ && value_ != INVALID_HANDLE_VALUE) CloseHandle(value_); value_ = INVALID_HANDLE_VALUE; }
};
void windows_check(bool success, const char* operation) {
    if (!success) throw Error(std::string(operation) + " (Windows error " + std::to_string(GetLastError()) + ").");
}
std::wstring registry_string(const wchar_t* subkey, const wchar_t* name) {
    DWORD size = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, subkey, name, RRF_RT_REG_SZ, nullptr, nullptr, &size) != ERROR_SUCCESS) throw Error("Cannot locate Steam in the current user's registry.");
    std::wstring value(size / sizeof(wchar_t), L'\0');
    if (RegGetValueW(HKEY_CURRENT_USER, subkey, name, RRF_RT_REG_SZ, nullptr, value.data(), &size) != ERROR_SUCCESS) throw Error("Cannot read Steam path.");
    while (!value.empty() && value.back() == L'\0') value.pop_back();
    return value;
}
void launch(const Path& executable, std::wstring arguments, bool wait) {
    std::wstring command = L"\"" + executable.wstring() + L"\"" + (arguments.empty() ? L"" : L" " + arguments);
    STARTUPINFOW startup{}; startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    windows_check(CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE,
                                 CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process) != FALSE, "Cannot start process");
    Handle process_handle(process.hProcess), thread_handle(process.hThread);
    if (wait) {
        const auto result = WaitForSingleObject(process.hProcess, 15000);
        if (result != WAIT_OBJECT_0) throw Error("Timed out waiting for Steam to stop.");
    }
}
std::string normalize_vdf(std::string content) {
    std::string result;
    result.reserve(content.size());
    for (size_t i = 0; i < content.size(); ++i) {
        if (content[i] == '\r') { result += '\n'; if (i + 1 < content.size() && content[i + 1] == '\n') ++i; }
        else result += content[i];
    }
    return result;
}
void write_vdf(const Path& path, std::string_view value) {
    std::string windows;
    windows.reserve(value.size() + value.size() / 20);
    for (char c : value) { if (c == '\n') windows += '\r'; windows += c; }
    write_file(path, windows);
}
}
Path executable_directory() {
    std::wstring buffer(32768, L'\0');
    const DWORD count = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (!count || count >= buffer.size()) throw Error("Cannot locate executable.");
    buffer.resize(count);
    return Path(buffer).parent_path();
}
Path default_data_directory() {
    PWSTR value = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &value))) throw Error("Cannot locate application data directory.");
    Path path(value);
    CoTaskMemFree(value);
    return path / L"Kettle";
}
std::string read_file(const Path& path, size_t limit) {
    const auto length = std::filesystem::file_size(path);
    if (length > limit) throw Error("File exceeds the supported size limit.");
    Handle stream(CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ | FILE_SHARE_WRITE,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr));
    if (stream.get() == INVALID_HANDLE_VALUE) throw Error("Cannot read file.");
    std::string value(static_cast<size_t>(length), '\0');
    // The CRT reader split these bounded files into thousands of small reads.
    // Preserve read/write sharing and reject short reads, using larger transfers.
    size_t offset = 0;
    while (offset < value.size()) {
        const auto requested = static_cast<DWORD>(std::min<size_t>(value.size() - offset,1024 * 1024));
        DWORD received = 0;
        if (!ReadFile(stream.get(),value.data() + offset,requested,&received,nullptr) || received != requested) throw Error("Cannot read complete file.");
        offset += received;
    }
    return value;
}
void write_file(const Path& path, std::string_view value) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream || !stream.write(value.data(), static_cast<std::streamsize>(value.size()))) throw Error("Cannot write file.");
    stream.close();
    if (!stream) throw Error("Cannot finish writing file.");
}
void atomic_write(const Path& path, std::string_view value) {
    if (!path.parent_path().empty()) std::filesystem::create_directories(path.parent_path());
    GUID guid{};
    if (FAILED(CoCreateGuid(&guid))) throw Error("Cannot create temporary file name.");
    wchar_t suffix[40]{};
    StringFromGUID2(guid, suffix, 40);
    Path temporary = path; temporary += std::wstring(L".") + suffix + L".tmp";
    try {
        Handle stream(CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
        windows_check(stream.get() != INVALID_HANDLE_VALUE, "Cannot create temporary file");
        size_t offset = 0;
        while (offset < value.size()) {
            const DWORD requested = static_cast<DWORD>(std::min<size_t>(value.size() - offset, 1024 * 1024));
            DWORD written = 0;
            windows_check(WriteFile(stream.get(), value.data() + offset, requested, &written, nullptr) && written == requested, "Cannot write temporary file");
            offset += written;
        }
        windows_check(FlushFileBuffers(stream.get()) != FALSE, "Cannot flush temporary file");
        stream.close();
        if (std::filesystem::exists(path)) windows_check(ReplaceFileW(path.c_str(), temporary.c_str(), nullptr, 0, nullptr, nullptr) != FALSE, "Cannot replace file");
        else windows_check(MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH) != FALSE, "Cannot publish file");
    } catch (...) { std::error_code ignored; std::filesystem::remove(temporary, ignored); throw; }
}
std::string dpapi_encrypt(std::string_view value, std::string_view entropy, bool steam_format) {
    if (value.size() > MAXDWORD || entropy.size() > MAXDWORD) throw Error("Encryption input is too large.");
    DATA_BLOB input{static_cast<DWORD>(value.size()), reinterpret_cast<BYTE*>(const_cast<char*>(value.data()))};
    DATA_BLOB extra{static_cast<DWORD>(entropy.size()), reinterpret_cast<BYTE*>(const_cast<char*>(entropy.data()))};
    DATA_BLOB output{};
    windows_check(CryptProtectData(&input, steam_format ? L"BObfuscateBuffer" : L"Kettle account store",
                    entropy.empty() ? nullptr : &extra, nullptr, nullptr,
                    steam_format ? 0x11 : CRYPTPROTECT_UI_FORBIDDEN, &output) != FALSE, "Cannot protect account data");
    std::unique_ptr<BYTE, decltype(&LocalFree)> owned(output.pbData, &LocalFree);
    return std::string(reinterpret_cast<char*>(output.pbData), output.cbData);
}
std::string dpapi_decrypt(std::string_view value, std::string_view entropy) {
    if (value.size() > MAXDWORD || entropy.size() > MAXDWORD) throw Error("Encrypted input is too large.");
    DATA_BLOB input{static_cast<DWORD>(value.size()), reinterpret_cast<BYTE*>(const_cast<char*>(value.data()))};
    DATA_BLOB extra{static_cast<DWORD>(entropy.size()), reinterpret_cast<BYTE*>(const_cast<char*>(entropy.data()))};
    DATA_BLOB output{};
    windows_check(CryptUnprotectData(&input, nullptr, entropy.empty() ? nullptr : &extra, nullptr, nullptr,
                                     CRYPTPROTECT_UI_FORBIDDEN, &output) != FALSE, "Cannot unlock account data for this Windows user");
    std::unique_ptr<BYTE, decltype(&LocalFree)> owned(output.pbData, &LocalFree);
    return std::string(reinterpret_cast<char*>(output.pbData), output.cbData);
}
std::string hex(std::string_view bytes) {
    constexpr char digits[] = "0123456789abcdef";
    std::string output; output.reserve(bytes.size() * 2);
    for (unsigned char byte : bytes) { output += digits[byte >> 4]; output += digits[byte & 15]; }
    return output;
}
std::string unbase64url(std::string_view value) {
    std::string base(value);
    for (char& c : base) { if (c == '-') c = '+'; else if (c == '_') c = '/'; }
    while (base.size() % 4) base += '=';
    if (base.size() > MAXDWORD) throw Error("Invalid token payload.");
    DWORD size = 0;
    if (!CryptStringToBinaryA(base.data(), static_cast<DWORD>(base.size()), CRYPT_STRING_BASE64, nullptr, &size, nullptr, nullptr)) throw Error("Invalid token payload.");
    std::string output(size, '\0');
    if (!CryptStringToBinaryA(base.data(), static_cast<DWORD>(base.size()), CRYPT_STRING_BASE64, reinterpret_cast<BYTE*>(output.data()), &size, nullptr, nullptr)) throw Error("Invalid token payload.");
    output.resize(size);
    return output;
}
std::string clipboard_text() {
    windows_check(OpenClipboard(nullptr) != FALSE, "Cannot open clipboard");
    struct Close { ~Close() { CloseClipboard(); } } close;
    HANDLE handle = GetClipboardData(CF_UNICODETEXT);
    if (!handle) throw Error("Clipboard does not contain text.");
    auto* value = static_cast<const wchar_t*>(GlobalLock(handle));
    if (!value) throw Error("Cannot read clipboard text.");
    std::string output;
    try { output = utf8(value); } catch (...) { GlobalUnlock(handle); throw; }
    GlobalUnlock(handle);
    return output;
}
void set_clipboard(std::string_view value) {
    const auto converted = wide(value);
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, (converted.size() + 1) * sizeof(wchar_t));
    if (!memory) throw Error("Cannot allocate clipboard text.");
    auto* data = GlobalLock(memory);
    if (!data) { GlobalFree(memory); throw Error("Cannot prepare clipboard text."); }
    memcpy(data, converted.c_str(), (converted.size() + 1) * sizeof(wchar_t));
    GlobalUnlock(memory);
    if (!OpenClipboard(nullptr)) { GlobalFree(memory); throw Error("Cannot open clipboard."); }
    EmptyClipboard();
    if (!SetClipboardData(CF_UNICODETEXT, memory)) { CloseClipboard(); GlobalFree(memory); throw Error("Cannot copy text."); }
    CloseClipboard();
}
void open_url(std::string_view url) {
    const auto value = wide(url);
    if (reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", value.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) <= 32) throw Error("Cannot open profile in browser.");
}
Store::Store(Path directory) : directory_(std::filesystem::absolute(std::move(directory))) {
    std::filesystem::create_directories(directory_);
    lock_ = CreateFileW((directory_ / L"store.lock").c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (lock_ == INVALID_HANDLE_VALUE) throw Error("This data directory is already in use or cannot be opened.");
}
Store::~Store() { if (lock_ != INVALID_HANDLE_VALUE) CloseHandle(lock_); }
Json Store::load() const {
    const auto path = directory_ / L"accounts.kettle";
    if (!std::filesystem::exists(path)) return Json{{"accounts", Json::object()}, {"settings", Json::object()}};
    const auto encrypted = read_file(path);
    if (!encrypted.starts_with("KETTLE1\n")) throw Error("Unrecognized account store; original file kept unchanged.");
    auto plain = dpapi_decrypt(std::string_view(encrypted).substr(8));
    Json result;
    try { result = parse_json(plain); } catch (...) { SecureZeroMemory(plain.data(), plain.size()); throw; }
    SecureZeroMemory(plain.data(), plain.size());
    if (!result.is_object() || !result.contains("accounts") || !result.contains("settings") || !result["settings"].is_object()) throw Error("Invalid account store; original file kept unchanged.");
    validate_accounts(result["accounts"]);
    return result;
}
void Store::save(const Json& accounts, const Json& settings) const {
    validate_accounts(accounts);
    auto plain = accounts.dump();
    std::string encrypted;
    try {
        // Same compact JSON bytes, without cloning the entire document into a
        // temporary JSON wrapper before serialization.
        plain.insert(0,"{\"accounts\":");
        plain += ",\"settings\":"; plain += settings.dump(); plain += '}';
        encrypted = dpapi_encrypt(plain);
    } catch (...) { SecureZeroMemory(plain.data(), plain.size()); throw; }
    SecureZeroMemory(plain.data(), plain.size());
    if (encrypted.size() > DocumentLimit - 8) throw Error("Account store exceeds the supported size limit; previous data kept unchanged.");
    encrypted.insert(0,"KETTLE1\n");
    atomic_write(directory_ / L"accounts.kettle", encrypted);
}
void switch_steam_account(const std::string& username, const Json& account, bool auto_launch) {
    const auto steam = Path(registry_string(L"SOFTWARE\\Valve\\Steam", L"SteamPath"));
    const auto config = steam / L"config";
    if (!std::filesystem::exists(config / L"config.vdf") || !std::filesystem::exists(config / L"loginusers.vdf")) throw Error("Please open Steam and login to any account first to create the necessary config files.");
    DWORD pid = 0, size = sizeof(pid);
    if (RegGetValueW(HKEY_CURRENT_USER, L"SOFTWARE\\Valve\\Steam\\ActiveProcess", L"pid", RRF_RT_REG_DWORD, nullptr, &pid, &size) == ERROR_SUCCESS && pid) {
        wchar_t system[MAX_PATH]{}; GetSystemDirectoryW(system, MAX_PATH);
        launch(Path(system) / L"taskkill.exe", L"/F /PID " + std::to_wstring(pid) + L" /T", true);
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    const auto id = text(account, "steamid");
    const auto previous_config = normalize_vdf(read_file(config / L"config.vdf"));
    const auto updated_config = config_account(previous_config, username, id);
    if (updated_config != previous_config) write_vdf(config / L"config.vdf", updated_config);
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    write_vdf(config / L"loginusers.vdf", login_users(normalize_vdf(read_file(config / L"loginusers.vdf")), username, id, text(account, "persona_name", username), std::to_string(now)));
    const auto crc = crc_key(username);
    const auto encrypted = hex(dpapi_encrypt(text(account, "jwt"), username, true));
    std::wstring local_app_data(32768, L'\0');
    const auto local_length = GetEnvironmentVariableW(L"LOCALAPPDATA", local_app_data.data(), static_cast<DWORD>(local_app_data.size()));
    if (!local_length || local_length >= local_app_data.size()) throw Error("LOCALAPPDATA is unavailable.");
    local_app_data.resize(local_length);
    const auto local = Path(local_app_data) / L"Steam";
    std::filesystem::create_directories(local);
    const auto local_file = local / L"local.vdf";
    write_vdf(local_file, std::filesystem::exists(local_file) ? connect_cache(normalize_vdf(read_file(local_file)), crc, encrypted) : new_local_vdf(crc, encrypted));
    // This path and the complete replacement document intentionally match Python.
    const auto userdata = Path(L"C:\\Program Files (x86)\\Steam") / L"userdata" / wide(steamid3(id)) / L"config";
    std::filesystem::create_directories(userdata);
    write_vdf(userdata / L"localconfig.vdf", local_config_vdf(id));
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"SOFTWARE\\Valve\\Steam", 0, KEY_SET_VALUE, &key) != ERROR_SUCCESS) throw Error("Failed to write to registry.");
    const auto name = wide(username);
    const auto status = RegSetValueExW(key, L"AutoLoginUser", 0, REG_SZ, reinterpret_cast<const BYTE*>(name.c_str()), static_cast<DWORD>((name.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
    if (status != ERROR_SUCCESS) throw Error("Failed to write to registry.");
    if (auto_launch && std::filesystem::exists(steam / L"steam.exe")) {
        const auto options = account.value("options", Json::object());
        const auto arguments = options.value("launch_override", false) ? wide(trim(text(account, "launch_options"))) : L"";
        launch(steam / L"steam.exe", arguments, false);
    }
}
}
