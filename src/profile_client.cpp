#include "profile_client.hpp"
#include "windows.hpp"
#include <Windows.h>
#include <winhttp.h>
#include <objbase.h>
#include <xmllite.h>
#include <shlwapi.h>
#include <wrl/client.h>
#include <atomic>
#include <chrono>
#include <map>
#include <mutex>

namespace kettle {
using Clock = std::chrono::steady_clock;
namespace {
struct Internet {
    std::atomic<HINTERNET> value{nullptr};
    explicit Internet(HINTERNET handle = nullptr) : value(handle) {}
    ~Internet() { close(); }
    void close() { if (auto handle = value.exchange(nullptr)) WinHttpCloseHandle(handle); }
    HINTERNET get() const { return value.load(); }
};
class RequestDeadline {
    PTP_TIMER timer_ = nullptr;
public:
    RequestDeadline(Internet& request, Clock::time_point deadline) {
        timer_ = CreateThreadpoolTimer([](PTP_CALLBACK_INSTANCE, void* context, PTP_TIMER) {
            static_cast<Internet*>(context)->close();
        }, &request, nullptr);
        if (!timer_) throw Error("Cannot initialize request deadline.");
        const auto ticks = std::max<int64_t>(1, std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - Clock::now()).count() / 100);
        ULARGE_INTEGER due{}; due.QuadPart = static_cast<ULONGLONG>(-ticks);
        FILETIME time{due.LowPart,due.HighPart};
        SetThreadpoolTimer(timer_,&time,0,0);
    }
    ~RequestDeadline() {
        SetThreadpoolTimer(timer_,nullptr,0,0);
        WaitForThreadpoolTimerCallbacks(timer_,TRUE);
        CloseThreadpoolTimer(timer_);
    }
    RequestDeadline(const RequestDeadline&) = delete;
    RequestDeadline& operator=(const RequestDeadline&) = delete;
};
std::string encoded(std::string_view value) {
    constexpr char hex[] = "0123456789ABCDEF";
    std::string output;
    for (unsigned char c : value) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') output += static_cast<char>(c);
        else { output += '%'; output += hex[c >> 4]; output += hex[c & 15]; }
    }
    return output;
}
Json xml_profile(std::string_view bytes) {
    const auto initialized = CoInitializeEx(nullptr,COINIT_MULTITHREADED);
    if (FAILED(initialized) && initialized != RPC_E_CHANGED_MODE) throw Error("Cannot initialize profile XML apartment.");
    struct Apartment { HRESULT result; ~Apartment() { if (SUCCEEDED(result)) CoUninitialize(); } } apartment{initialized};
    using Microsoft::WRL::ComPtr;
    ComPtr<IStream> stream(SHCreateMemStream(reinterpret_cast<const BYTE*>(bytes.data()), static_cast<UINT>(bytes.size())));
    ComPtr<IXmlReader> reader;
    if (!stream || FAILED(CreateXmlReader(IID_PPV_ARGS(&reader), nullptr))) throw Error("Cannot create profile XML reader.");
    if (FAILED(reader->SetProperty(XmlReaderProperty_DtdProcessing, DtdProcessing_Prohibit)) || FAILED(reader->SetInput(stream.Get()))) throw Error("Cannot read profile XML.");
    std::map<std::wstring, std::string> values;
    std::wstring current;
    XmlNodeType type{};
    HRESULT status = S_OK;
    while ((status = reader->Read(&type)) == S_OK) {
        const wchar_t* value = nullptr; UINT size = 0;
        if (type == XmlNodeType_Element) { reader->GetLocalName(&value, &size); current.assign(value, size); }
        else if (type == XmlNodeType_EndElement) current.clear();
        else if (type == XmlNodeType_Text || type == XmlNodeType_CDATA) {
            reader->GetValue(&value, &size); values[current] += utf8(std::wstring_view(value, size));
        }
    }
    if (FAILED(status)) throw Error("Invalid public profile XML.");
    Json result = Json::object();
    for (const auto& [key, field] : std::initializer_list<std::pair<const wchar_t*, const char*>>{{L"steamID", "persona_name"}, {L"avatarFull", "avatar_url"}, {L"onlineState", "profile_state"}, {L"privacyState", "profile_visibility"}})
        if (values.contains(key) && !values[key].empty()) result[field] = values[key];
    if (values.contains(L"vacBanned")) result["vac_banned"] = trim(values[L"vacBanned"]) == "1";
    return result;
}
}
struct ProfileClient::Impl {
    Internet session{WinHttpOpen(L"Kettle/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0)};
    std::map<std::wstring, HINTERNET> connections;
    std::mutex mutex;
    Path cache;
    explicit Impl(Path directory) : cache(std::move(directory)) {
        if (!session.get()) throw Error("Cannot initialize HTTP transport.");
    }
    ~Impl() { for (auto [host, handle] : connections) WinHttpCloseHandle(handle); }
    std::string get(std::string_view url, std::stop_token stop, Clock::time_point deadline, size_t limit = 2 * 1024 * 1024) {
        if (stop.stop_requested() || Clock::now() >= deadline) throw Error("Profile refresh cancelled or timed out.");
        const auto uri = wide(url);
        URL_COMPONENTS parts{}; parts.dwStructSize = sizeof(parts);
        parts.dwHostNameLength = parts.dwUrlPathLength = parts.dwExtraInfoLength = static_cast<DWORD>(-1);
        if (!WinHttpCrackUrl(uri.c_str(), static_cast<DWORD>(uri.size()), 0, &parts) || parts.nScheme != INTERNET_SCHEME_HTTPS) throw Error("Profile transport requires HTTPS.");
        const std::wstring host(parts.lpszHostName, parts.dwHostNameLength);
        std::wstring path(parts.lpszUrlPath, parts.dwUrlPathLength);
        if (parts.dwExtraInfoLength) path.append(parts.lpszExtraInfo, parts.dwExtraInfoLength);
        HINTERNET connection = nullptr;
        {
            std::lock_guard lock(mutex);
            const auto key = host + L":" + std::to_wstring(parts.nPort);
            auto found = connections.find(key);
            if (found == connections.end()) {
                connection = WinHttpConnect(session.get(), host.c_str(), parts.nPort, 0);
                if (!connection) throw Error("Cannot connect to profile source.");
                connections.emplace(key, connection);
            } else connection = found->second;
        }
        Internet request(WinHttpOpenRequest(connection, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE));
        if (!request.get()) throw Error("Cannot create profile request.");
        RequestDeadline timer(request,deadline);
        std::stop_callback cancel(stop, [&request] { request.close(); });
        const auto timeout = [&] {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
            if (stop.stop_requested() || remaining <= 0) throw Error("Profile refresh cancelled or timed out.");
            const auto ms = static_cast<int>(std::min<int64_t>(remaining, 8000));
            WinHttpSetTimeouts(request.get(), ms, ms, ms, ms);
        };
        timeout();
        DWORD redirect = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        WinHttpSetOption(request.get(), WINHTTP_OPTION_REDIRECT_POLICY, &redirect, sizeof(redirect));
        if (!WinHttpSendRequest(request.get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) || !WinHttpReceiveResponse(request.get(), nullptr)) throw Error("Profile request failed.");
        DWORD status = 0, length = sizeof(status);
        if (!WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &length, WINHTTP_NO_HEADER_INDEX) || status != 200) throw Error("Profile source returned HTTP " + std::to_string(status) + ".");
        std::string result;
        char chunk[16384];
        for (;;) {
            timeout(); DWORD received = 0;
            if (!WinHttpReadData(request.get(), chunk, sizeof(chunk), &received)) throw Error("Cannot read profile response.");
            if (!received) break;
            if (result.size() + received > limit) throw Error("Profile response exceeds size limit.");
            result.append(chunk, received);
        }
        return result;
    }
};
ProfileClient::ProfileClient(Path cache) : impl_(std::make_unique<Impl>(std::move(cache))) {}
ProfileClient::~ProfileClient() = default;
Json ProfileClient::fetch(const Json& account, std::string_view key, std::stop_token stop) {
    const auto id = text(account, "steamid");
    if (id.empty() || id.find_first_not_of("0123456789") != std::string::npos) throw Error("Account has no valid Steam ID.");
    const auto deadline = Clock::now() + std::chrono::seconds(25);
    Json result = Json::object();
    const auto attempt = [&](auto&& operation) {
        try { operation(); }
        catch (const Error&) { if (stop.stop_requested()) throw; }
        catch (const Json::exception&) { if (stop.stop_requested()) throw; }
        catch (const std::filesystem::filesystem_error&) { if (stop.stop_requested()) throw; }
    };
    const auto api = [&](std::string path) { return parse_json(impl_->get("https://api.steampowered.com/" + path, stop, deadline)); };
    if (!key.empty()) {
        attempt([&] {
            const auto data = api("ISteamUser/GetPlayerSummaries/v2/?key=" + encoded(key) + "&steamids=" + id);
            const auto players = data.value("response", Json::object()).value("players", Json::array());
            if (players.empty()) return;
            const auto& player = players[0];
            if (player.contains("personaname")) result["persona_name"] = player["personaname"];
            if (player.contains("avatarfull")) result["avatar_url"] = player["avatarfull"];
            if (player.contains("communityvisibilitystate")) result["profile_visibility"] = player["communityvisibilitystate"] == 3 ? "public" : "private";
            const auto game = text(player,"gameid");
            result["currently_playing"] = game.empty() ? Json(nullptr) : Json(text(player,"gameextrainfo","App " + game));
            if (player.contains("personastate") && player["personastate"].is_number_integer()) {
                static constexpr const char* states[]{"Offline","Online","Busy","Away","Snooze","Looking to trade","Looking to play"};
                const auto state = player["personastate"].get<int>();
                if (state >= 0 && state < 7) result["profile_state"] = states[state];
            }
        });
    }
    if (text(result, "persona_name").empty() || text(result, "avatar_url").empty()) attempt([&] {
        auto baseline = xml_profile(impl_->get("https://steamcommunity.com/profiles/" + id + "?xml=1", stop, deadline));
        for (auto& [name, value] : baseline.items()) if (!result.contains(name)) result[name] = value;
    });
    if (!key.empty()) {
        attempt([&] {
            const auto data = api("ISteamUser/GetPlayerBans/v1/?key=" + encoded(key) + "&steamids=" + id);
            const auto players = data.value("players", Json::array());
            if (players.empty()) return;
            const auto& player = players[0];
            for (const auto& [source, target] : std::initializer_list<std::pair<const char*, const char*>>{{"VACBanned", "vac_banned"}, {"NumberOfGameBans", "game_ban_count"}, {"NumberOfVACBans", "vac_ban_count"}, {"CommunityBanned", "community_banned"}})
                if (player.contains(source) && !player[source].is_null()) result[target] = player[source];
        });
        attempt([&] {
            const auto data = api("IPlayerService/GetSteamLevel/v1/?key=" + encoded(key) + "&steamid=" + id);
            const auto response = data.value("response",Json::object());
            if (response.contains("player_level") && response["player_level"].is_number()) result["level"] = response["player_level"];
        });
        attempt([&] {
            const auto data = api("IPlayerService/GetOwnedGames/v1/?key=" + encoded(key) + "&steamid=" + id + "&include_played_free_games=1&appids_filter[0]=730");
            const auto response = data.value("response", Json::object());
            const auto games = response.value("games", Json::array());
            if (!games.empty()) result["owns_cs2"] = true;
            else if (response.contains("game_count")) result["owns_cs2"] = false;
        });
    }
    if (stop.stop_requested()) throw Error("Profile refresh cancelled.");
    if (result.empty()) throw Error("No profile source returned usable data.");
    const auto url = text(result, "avatar_url");
    if (!url.empty()) attempt([&] {
        const Path existing(wide(text(account, "avatar_path")));
        if (url == text(account, "avatar_url") && !existing.empty() && std::filesystem::exists(existing) && std::filesystem::file_size(existing)) { result["avatar_path"] = utf8(existing.wstring()); return; }
        const auto bytes = impl_->get(url, stop, deadline, 1024 * 1024);
        if (bytes.empty()) return;
        const auto path = impl_->cache / wide(id + ".jpg");
        atomic_write(path, bytes);
        result["avatar_path"] = utf8(path.wstring());
    });
    result["last_refreshed"] = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    return result;
}
}
