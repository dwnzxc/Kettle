#pragma once
#include "application.hpp"
namespace kettle {
enum class Mode { Choose, Cli, Gui, CheckRouting, CheckGui };
struct Startup { Mode mode = Mode::Choose; std::optional<Path> directory; std::vector<std::string> command; };
Startup startup_arguments(const std::vector<std::string>& arguments);
class CliAccountIndex {
    std::vector<std::string> accounts_;
    bool listed_ = false;
public:
    void capture(const Projection& view);
    void clear() { accounts_.clear(); listed_ = false; }
    std::string resolve(std::string_view reference) const;
};
class Console {
    HANDLE input_ = INVALID_HANDLE_VALUE, output_ = INVALID_HANDLE_VALUE;
    DWORD original_mode_ = 0;
    bool color_ = false, restore_mode_ = false;
public:
    enum class Tone { Accent, Muted, Error };
    Console();
    ~Console();
    void write(std::string_view value) const;
    void styled(std::string_view value, Tone tone) const;
    void banner(size_t accounts) const;
    void prompt() const;
    std::optional<std::string> line(bool secret = false) const;
};
int run_cli(const Startup& options);
}
