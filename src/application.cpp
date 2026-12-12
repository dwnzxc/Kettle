#include "application.hpp"
#include <algorithm>
#include <utility>
#include <unordered_set>

namespace kettle {
Workers::~Workers() { stop(); }
void Workers::stop() {
    for (auto& thread : threads_) thread.request_stop();
    ready_.notify_all();
    for (auto& thread : threads_) if (thread.joinable()) thread.join();
    threads_.clear();
    std::lock_guard lock(mutex_);
    jobs_.clear(); results_.clear();
}
bool Workers::submit(std::function<Completion(std::stop_token)> job) {
    std::lock_guard lock(mutex_);
    if (jobs_.size() >= 64) return false;
    if (threads_.empty()) for (int i = 0; i < 4; ++i) threads_.emplace_back([this](std::stop_token stop) {
        for (;;) {
            std::function<Completion(std::stop_token)> work;
            {
                std::unique_lock guard(mutex_);
                if (!ready_.wait(guard, stop, [this] { return !jobs_.empty(); }) || stop.stop_requested()) return;
                work = std::move(jobs_.front()); jobs_.pop_front();
            }
            Completion result = work(stop);
            if (stop.stop_requested()) return;
            std::function<void()> wake;
            {
                std::lock_guard guard(mutex_);
                results_.push_back(std::move(result)); wake = wake_;
            }
            if (wake) wake();
        }
    });
    jobs_.push_back(std::move(job)); ready_.notify_one();
    return true;
}
std::optional<Completion> Workers::pop() {
    std::lock_guard lock(mutex_);
    if (results_.empty()) return std::nullopt;
    auto result = std::move(results_.front()); results_.pop_front(); return result;
}
void Workers::wake(std::function<void()> callback) { std::lock_guard lock(mutex_); wake_ = std::move(callback); }
Application::Application(Path directory) : store_(std::move(directory)), profiles_(store_.directory() / L"avatars") {
    auto value = store_.load();
    accounts_ = std::move(value["accounts"]); settings_ = std::move(value["settings"]);
    if ((settings_.contains("steam_api_key") && !settings_["steam_api_key"].is_string()) ||
        (settings_.contains("auto_launch_steam") && !settings_["auto_launch_steam"].is_boolean())) throw Error("Invalid application settings.");
    for (const auto& [id, record] : accounts_.items()) { (void)record; generations_[id] = next_generation_++; }
}
Application::~Application() { workers_.stop(); }
void Application::commit(Json candidate, Json settings) {
    store_.save(candidate, settings);
    accounts_ = std::move(candidate); settings_ = std::move(settings);
    dirty_ = false; ++revision_;
}
void Application::commit_settings(Json settings) {
    // Save the complete current model before publishing the new preference,
    // without cloning accounts that this transaction never modifies.
    store_.save(accounts_,settings);
    settings_ = std::move(settings);
    dirty_ = false; ++revision_;
}
Json Application::show(std::string_view id) const {
    const auto found = accounts_.find(id);
    if (found == accounts_.end()) throw Error("Account not found.");
    return metadata_record(*found);
}
std::string Application::add(std::string_view input, bool refresh_profile) {
    auto added = parse_added_account(input);
    if (accounts_.contains(added.username)) throw Error("Account already exists.");
    auto next = accounts_; next[added.username] = std::move(added.record);
    commit(std::move(next), settings_);
    generations_[added.username] = next_generation_++;
    if (refresh_profile) refresh(added.username);
    return added.username;
}
size_t Application::import_file(const Path& path) {
    const auto imported = read_json(path); validate_accounts(imported);
    // Both objects have unique keys. Views remain valid until the commit below;
    // keep imported records separate from the object whose storage is replaced.
    std::unordered_set<std::string_view> existing;
    if (!imported.empty()) {
        existing.reserve(accounts_.size());
        for (const auto& [id, record] : accounts_.items()) { (void)record; existing.insert(id); }
    }
    std::vector<const Json::object_t::value_type*> added;
    for (const auto& item : imported.get_ref<const Json::object_t&>())
        if (!existing.contains(item.first)) added.push_back(&item);
    if (!added.empty()) {
        auto next = accounts_;
        auto& object = next.get_ref<Json::object_t&>(); object.reserve(object.size() + added.size());
        for (const auto* item : added) object.emplace_back(item->first,item->second);
        commit(std::move(next), settings_);
        for (const auto* item : added) generations_[item->first] = next_generation_++;
    }
    return added.size();
}
void Application::export_file(const Path& path) const { write_json(path, metadata(accounts_)); }
void Application::remove(std::string_view name) {
    const auto id = std::string(name);
    if (!accounts_.contains(id)) throw Error("Account not found.");
    auto next = accounts_; next.erase(id); commit(std::move(next), settings_);
    generations_[id] = next_generation_++;
}
void Application::set_launch(std::string_view name, bool enabled, std::string value) {
    const auto id = std::string(name);
    if (!accounts_.contains(id)) throw Error("Account not found.");
    auto next = accounts_;
    if (!next[id].contains("options")) next[id]["options"] = Json::object();
    next[id]["options"]["launch_override"] = enabled;
    next[id]["launch_options"] = std::move(value);
    commit(std::move(next), settings_);
}
void Application::set_api_key(std::string value) {
    auto next = settings_; next["steam_api_key"] = trim(value);
    commit_settings(std::move(next)); ++key_epoch_;
}
void Application::set_auto_launch(bool value) { auto next = settings_; next["auto_launch_steam"] = value; commit_settings(std::move(next)); }
bool Application::refresh(std::string id) {
    const auto found = accounts_.find(id);
    if (found == accounts_.end()) return false;
    const auto steamid = text(*found,"steamid");
    if (steamid.empty() || pending_.contains("r:" + id)) return false;
    const auto generation = generations_.at(id), epoch = key_epoch_;
    const auto key = text(settings_, "steam_api_key");
    Json input{{"steamid", steamid}, {"avatar_url", text(*found, "avatar_url")}, {"avatar_path", text(*found, "avatar_path")}};
    const bool submitted = workers_.submit([this, id, generation, epoch, key, input = std::move(input)](std::stop_token stop) {
        Completion result; result.id = id; result.generation = generation; result.key_epoch = epoch;
        try { result.observations = profiles_.fetch(input, key, stop); }
        catch (const std::exception&) { result.error = "Could not refresh profile for " + id + "."; }
        return result;
    });
    if (submitted) pending_.insert("r:" + id);
    return submitted;
}
void Application::pump() {
    while (backlog_cursor_ < backlog_.size() && pending_.size() < 64) {
        auto id = backlog_[backlog_cursor_++];
        refresh(std::move(id));
    }
    if (backlog_cursor_ == backlog_.size()) { backlog_.clear(); backlog_cursor_ = 0; }
}
void Application::refresh_all() {
    backlog_.clear(); backlog_cursor_ = 0;
    for (const auto& [id, record] : accounts_.items()) { (void)record; backlog_.push_back(id); }
    pump();
}
bool Application::switch_account(std::string id) {
    if (switching_) throw Error("An account switch is already in progress.");
    if (!accounts_.contains(id)) throw Error("Account not found.");
    const auto record = accounts_[id];
    if (text(record, "jwt").empty()) throw Error("This account has no login token. Add it using User----Token.");
    const auto generation = generations_.at(id);
    const auto launch = settings_.value("auto_launch_steam", true);
    const bool submitted = workers_.submit([id, record, generation, launch](std::stop_token stop) {
        Completion result; result.id = id; result.generation = generation; result.switching = true;
        if (stop.stop_requested()) return result;
        try { switch_steam_account(id, record, launch); }
        catch (const std::exception& error) { result.error = error.what(); }
        return result;
    });
    if (submitted) { switching_ = true; pending_.insert("s:" + id); }
    return submitted;
}
void Application::poll() {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(4);
    for (int count = 0; count < 32; ++count) {
        auto result = workers_.pop(); if (!result) break;
        pending_.erase(std::string(result->switching ? "s:" : "r:") + result->id);
        if (result->switching) {
            switching_ = false;
            if (!result->error.empty()) last_error_ = result->error;
            if (notify_) notify_(result->error.empty() ? "Steam account prepared: " + result->id : result->error,result->error.empty() ? NoticeKind::Info : NoticeKind::Error);
        } else if (accounts_.contains(result->id) && generations_[result->id] == result->generation) {
            if (result->key_epoch != key_epoch_) refresh(result->id);
            else if (!result->error.empty()) { last_error_ = result->error; if (notify_) notify_(result->error,NoticeKind::Error); }
            else {
                auto merged = merge_profile(accounts_[result->id], result->observations);
                validate_account(result->id,merged);
                accounts_[result->id] = std::move(merged);
                ++revision_;
                if (!dirty_) commit_at_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(75);
                dirty_ = true;
            }
        }
        if (std::chrono::steady_clock::now() >= deadline) break;
    }
    pump();
    if (dirty_ && std::chrono::steady_clock::now() >= commit_at_) {
        commit_at_ = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        flush();
    }
}
void Application::flush() { if (dirty_) { store_.save(accounts_, settings_); dirty_ = false; } }
void Application::cancel() { workers_.stop(); pending_.clear(); backlog_.clear(); backlog_cursor_ = 0; switching_ = false; }
DWORD Application::commit_delay() const {
    if (!dirty_) return INFINITE;
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(commit_at_ - std::chrono::steady_clock::now()).count();
    return static_cast<DWORD>(std::clamp<int64_t>(remaining, 1, 5000));
}
}
