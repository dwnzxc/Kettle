#pragma once
#include "windows.hpp"
#include "profile_client.hpp"
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <set>
#include <thread>
#include <utility>

namespace kettle {
struct Completion {
    std::string id;
    uint64_t generation = 0, key_epoch = 0;
    bool switching = false;
    Json observations = Json::object();
    std::string error;
};
class Workers {
    std::mutex mutex_;
    std::condition_variable_any ready_;
    std::deque<std::function<Completion(std::stop_token)>> jobs_;
    std::deque<Completion> results_;
    std::vector<std::jthread> threads_;
    std::function<void()> wake_;
public:
    ~Workers();
    bool submit(std::function<Completion(std::stop_token)> job);
    std::optional<Completion> pop();
    void stop();
    void wake(std::function<void()> callback);
};
enum class NoticeKind { Info, Error };
class Application {
    Store store_;
    Json accounts_, settings_;
    ProfileClient profiles_;
    Workers workers_;
    std::map<std::string, uint64_t> generations_;
    std::set<std::string> pending_;
    std::vector<std::string> backlog_;
    size_t backlog_cursor_ = 0;
    uint64_t next_generation_ = 1, key_epoch_ = 0, revision_ = 0;
    bool dirty_ = false, switching_ = false;
    std::chrono::steady_clock::time_point commit_at_{};
    std::function<void(std::string,NoticeKind)> notify_;
    std::string last_error_;
    void commit(Json candidate, Json settings);
    void commit_settings(Json settings);
    void pump();
public:
    explicit Application(Path directory);
    ~Application();
    const Json& accounts() const { return accounts_; }
    const Json& settings() const { return settings_; }
    const Path& directory() const { return store_.directory(); }
    uint64_t revision() const { return revision_; }
    void notify(std::function<void(std::string,NoticeKind)> callback) { notify_ = std::move(callback); }
    void wake(std::function<void()> callback) { workers_.wake(std::move(callback)); }
    Json show(std::string_view id) const;
    std::string add(std::string_view input, bool refresh_profile = true);
    size_t import_file(const Path& path);
    void export_file(const Path& path) const;
    void remove(std::string_view id);
    void set_launch(std::string_view id, bool enabled, std::string value);
    void set_api_key(std::string value);
    void set_auto_launch(bool value);
    bool refresh(std::string id);
    void refresh_all();
    bool switch_account(std::string id);
    void poll();
    void flush();
    void cancel();
    std::string take_error() { return std::exchange(last_error_, {}); }
    bool busy() const { return !pending_.empty() || backlog_cursor_ < backlog_.size(); }
    DWORD commit_delay() const;
};
}
