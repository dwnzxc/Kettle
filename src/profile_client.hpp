#pragma once
#include "accounts.hpp"
#include <memory>
#include <stop_token>
namespace kettle {
class ProfileClient {
    struct Impl;
    std::unique_ptr<Impl> impl_;
public:
    explicit ProfileClient(Path cache);
    ~ProfileClient();
    ProfileClient(const ProfileClient&) = delete;
    ProfileClient& operator=(const ProfileClient&) = delete;
    Json fetch(const Json& account, std::string_view api_key, std::stop_token stop);
};
}
