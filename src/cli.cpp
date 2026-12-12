#include "cli.hpp"
#include <atomic>
#include <charconv>
#include <chrono>
#include <thread>
#include <unordered_map>

namespace kettle {
namespace {
std::atomic<bool> interrupted = false;
BOOL WINAPI console_event(DWORD event) {
    if (event == CTRL_C_EVENT || event == CTRL_BREAK_EVENT) { interrupted = true; return TRUE; }
    return FALSE;
}
bool usable(HANDLE handle) { return handle && handle != INVALID_HANDLE_VALUE && GetFileType(handle) != FILE_TYPE_UNKNOWN; }
constexpr auto help =
    "Kettle\n"
    "  --cli [command]       Terminal mode; no command opens the interactive prompt\n"
    "  --gui                 Graphical mode\n"
    "  --data-dir <folder>    Use a separate protected account store\n\n"
    "Commands:\n"
    "  list [search] [--json] List accounts with 1-based indexes (text mode)\n"
    "  show <account>         Show public account details\n"
    "  add                    Add User----Token from the clipboard\n"
    "  add --stdin [--no-refresh]  Read User----Token from hidden stdin\n"
    "  switch <index|account> Switch using the latest numbered list\n"
    "  switch --name <account>  Use a literal username, including numeric names\n"
    "  refresh <account>      Refresh public profile information\n"
    "  refresh-all            Refresh all accounts\n"
    "  import <file.json>     Import existing account records\n"
    "  export <file.json>     Export metadata only; login tokens are excluded\n"
    "  remove <account>       Remove a saved account\n"
    "  launch <account> off   Disable launch-option override\n"
    "  launch <account> on <options>  Save launch options\n"
    "  api-key                Read the Steam API key from hidden stdin\n"
    "  auto-launch on|off     Start Steam after preparing an account\n"
    "  help | exit\n";
void wait_for(Application& app, bool fail_on_job_error = true) {
    while (app.busy()) {
        if (interrupted.exchange(false)) { app.cancel(); throw Error("Operation cancelled."); }
        app.poll(); std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    app.poll(); app.flush();
    if (const auto error = app.take_error(); !error.empty() && fail_on_job_error) throw Error(error);
}
int execute(Application& app, const std::vector<std::string>& args, const Console& console, CliAccountIndex& indexes) {
    if (args.empty()) return 0;
    app.take_error();
    const auto& command = args[0];
    const auto require = [&](size_t count) { if (args.size() != count) throw Error("Incorrect arguments. Use help for command syntax."); };
    if (command == "help") { console.write(help); return 0; }
    if (command == "list") {
        std::string query; bool as_json = false;
        for (size_t i = 1; i < args.size(); ++i) if (args[i] == "--json") as_json = true; else { if (!query.empty()) query += ' '; query += args[i]; }
        const auto view = project(app.accounts(), query, {});
        if (!as_json) indexes.capture(view);
        Json output = Json::object();
        std::unordered_map<std::string_view,const Json*> records;
        if (as_json && view.matches) {
            records.reserve(view.matches);
            for (const auto& row : view.rows) if (!row.group) records.emplace(row.id,nullptr);
            for (const auto& [id,record] : app.accounts().items())
                if (const auto found = records.find(id); found != records.end()) found->second = &record;
            output.get_ref<Json::object_t&>().reserve(view.matches);
        }
        size_t index = 0;
        const auto digits = std::to_string(view.matches).size();
        for (const auto& row : view.rows) {
            if (row.group) { if (!as_json) console.styled("\n  " + std::string(category_name(row.category)) + "\n",Console::Tone::Muted); continue; }
            // No controller mutation occurs during this listing. Record views
            // avoid repeated linear searches while preserving display order.
            if (as_json) output.get_ref<Json::object_t&>().emplace_back(row.id,metadata_record(*records.at(row.id)));
            else {
                const auto number = std::to_string(++index);
                console.styled("  " + std::string(digits - number.size(),' ') + "[" + number + "] ",Console::Tone::Accent);
                console.write(row.id);
                if (row.label != row.id) console.styled("  " + row.label,Console::Tone::Muted);
                console.write("\n");
            }
        }
        if (as_json) console.write(output.dump(2) + "\n");
        else console.styled("\n  " + std::to_string(view.matches) + " account(s)\n",Console::Tone::Muted);
    } else if (command == "show") { require(2); console.write(app.show(args[1]).dump(2) + "\n"); }
    else if (command == "add") {
        std::string input;
        bool from_stdin = false, refresh = true;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "--stdin") from_stdin = true;
            else if (args[i] == "--no-refresh") refresh = false;
            else throw Error("Use add [--stdin] [--no-refresh].");
        }
        if (from_stdin) { const auto line = console.line(true); if (!line) throw Error("No account text received."); input = *line; }
        else input = clipboard_text();
        const auto name = app.add(input, refresh); SecureZeroMemory(input.data(), input.size());
        indexes.clear();
        console.write("Added " + name + ".\n"); wait_for(app, false);
    } else if (command == "switch") {
        std::string id;
        if (args.size() == 3 && args[1] == "--name") id = args[2];
        else { require(2); id = indexes.resolve(args[1]); }
        if (!app.switch_account(std::move(id))) throw Error("Worker queue is full; try again shortly.");
        wait_for(app);
    }
    else if (command == "refresh") { require(2); if (!app.refresh(args[1])) throw Error("No matching account/Steam ID, or refresh already queued."); wait_for(app); }
    else if (command == "refresh-all") { require(1); app.refresh_all(); wait_for(app); }
    else if (command == "import") {
        require(2); const auto count = app.import_file(Path(wide(args[1])));
        if (count) indexes.clear();
        console.write("Imported " + std::to_string(count) + " account(s).\n");
    }
    else if (command == "export") { require(2); app.export_file(Path(wide(args[1]))); console.write("Exported account metadata; login credentials excluded.\n"); }
    else if (command == "remove") { require(2); app.remove(args[1]); indexes.clear(); console.write("Account removed.\n"); }
    else if (command == "launch") {
        if (args.size() == 3 && args[2] == "off") app.set_launch(args[1], false, "");
        else if (args.size() == 4 && args[2] == "on") app.set_launch(args[1], true, args[3]);
        else throw Error("Use launch <account> off or launch <account> on \"options\".");
        console.write("Launch options saved.\n");
    } else if (command == "api-key") {
        require(1); console.write("Steam API key: "); const auto key = console.line(true);
        if (!key) throw Error("No API key received."); app.set_api_key(*key); console.write("API key saved.\n");
    } else if (command == "auto-launch") {
        require(2); if (args[1] != "on" && args[1] != "off") throw Error("Use auto-launch on or off.");
        app.set_auto_launch(args[1] == "on"); console.write("Auto-launch preference saved.\n");
    } else throw Error("Unknown command. Use help for command syntax.");
    return 0;
}
}
void CliAccountIndex::capture(const Projection& view) {
    accounts_.clear();
    accounts_.reserve(view.matches);
    for (const auto& row : view.rows) if (!row.group) accounts_.push_back(row.id);
    listed_ = true;
}
std::string CliAccountIndex::resolve(std::string_view reference) const {
    if (reference.empty() || reference.find_first_not_of("0123456789") != std::string_view::npos) return std::string(reference);
    if (!listed_) throw Error("Run list first to select an account by index.");
    size_t index = 0;
    const auto parsed = std::from_chars(reference.data(),reference.data() + reference.size(),index);
    if (parsed.ec != std::errc{} || parsed.ptr != reference.data() + reference.size() || index == 0 || index > accounts_.size())
        throw Error("Account index is out of range. Use a number from the latest list.");
    return accounts_[index - 1];
}
Startup startup_arguments(const std::vector<std::string>& args) {
    Startup result;
    for (size_t i = 0; i < args.size(); ++i) {
        const auto& arg = args[i];
        if (arg == "--cli" || arg == "--gui") {
            if (result.mode != Mode::Choose) throw Error("Select only one interface.");
            result.mode = arg == "--cli" ? Mode::Cli : Mode::Gui;
        } else if (arg == "--data-dir") {
            if (++i == args.size()) throw Error("--data-dir requires a folder.");
            result.directory = Path(wide(args[i]));
        } else if (arg == "--check-routing") result.mode = Mode::CheckRouting;
        else if (arg == "--check-gui") result.mode = Mode::CheckGui;
        else if (arg == "--help" || arg == "-h") { result.mode = Mode::Cli; result.command = {"help"}; }
        else {
            if (result.mode == Mode::Choose) result.mode = Mode::Cli;
            result.command.insert(result.command.end(), args.begin() + static_cast<std::ptrdiff_t>(i), args.end());
            break;
        }
    }
    if (result.mode == Mode::Gui && !result.command.empty()) throw Error("GUI mode does not accept terminal commands.");
    return result;
}
Console::Console() {
    bool allocated = false;
    input_ = GetStdHandle(STD_INPUT_HANDLE); output_ = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!usable(output_)) {
        if (!AttachConsole(ATTACH_PARENT_PROCESS) && GetLastError() != ERROR_ACCESS_DENIED) {
            if (!AllocConsole()) throw Error("Cannot open a terminal.");
            allocated = true;
            SetConsoleTitleW(L"Kettle");
        }
        input_ = GetStdHandle(STD_INPUT_HANDLE); output_ = GetStdHandle(STD_OUTPUT_HANDLE);
    }
    SetConsoleOutputCP(CP_UTF8);
    if (GetConsoleMode(output_,&original_mode_)) {
        restore_mode_ = SetConsoleMode(output_,original_mode_ | ENABLE_VIRTUAL_TERMINAL_PROCESSING) != FALSE;
        color_ = restore_mode_ && GetEnvironmentVariableW(L"NO_COLOR",nullptr,0) == 0;
        if (allocated && GetEnvironmentVariableW(L"WT_SESSION",nullptr,0) == 0) {
            CONSOLE_FONT_INFOEX font{}; font.cbSize = sizeof(font);
            if (GetCurrentConsoleFontEx(output_,FALSE,&font)) {
                font.dwFontSize.Y = 20; font.dwFontSize.X = 0; font.FontFamily = FF_MODERN; font.FontWeight = FW_NORMAL;
                wcscpy_s(font.FaceName,L"Consolas"); SetCurrentConsoleFontEx(output_,FALSE,&font);
            }
        }
    }
    SetConsoleCtrlHandler(console_event, TRUE);
}
Console::~Console() {
    if (restore_mode_) SetConsoleMode(output_,original_mode_);
    SetConsoleCtrlHandler(console_event,FALSE);
}
void Console::styled(std::string_view value, Tone tone) const {
    if (color_) write(tone == Tone::Accent ? "\x1b[33m" : tone == Tone::Muted ? "\x1b[90m" : "\x1b[31m");
    write(value);
    if (color_) write("\x1b[0m");
}
void Console::banner(size_t accounts) const {
    constexpr std::string_view pot[]{
        "       (  )  (       ",
        "        ) (  )       ",
        "       .-===-.       ",
        "      /       \\___   ",
        "     |         |  \\  ",
        "  ___|         |   | ",
        "  \\  |         |__/  ",
        "   \\_.         .'    ",
        "      '-------'      "
    };
    write("\n");
    for (size_t i = 0; i < std::size(pot); ++i) {
        styled("  " + std::string(pot[i]),Tone::Accent);
        if (i == 2) styled("  k e t t l e",Tone::Accent);
        else if (i == 3) styled("  account library",Tone::Muted);
        else if (i == 4) styled("  " + std::to_string(accounts) + (accounts == 1 ? " account" : " accounts"),Tone::Muted);
        else if (i == 6) styled("  list  ->  switch <number>",Tone::Muted);
        else if (i == 7) styled("  help  /  exit",Tone::Muted);
        write("\n");
    }
    styled("\n  ------------------------------------------------\n",Tone::Muted);
}
void Console::prompt() const { write("\n"); styled("  > ",Tone::Accent); }
void Console::write(std::string_view value) const {
    DWORD mode = 0, written = 0;
    if (GetConsoleMode(output_, &mode)) {
        const auto converted = wide(value);
        if (!WriteConsoleW(output_, converted.data(), static_cast<DWORD>(converted.size()), &written, nullptr)) throw Error("Cannot write to terminal.");
    } else if (!WriteFile(output_, value.data(), static_cast<DWORD>(value.size()), &written, nullptr)) throw Error("Cannot write command output.");
}
std::optional<std::string> Console::line(bool secret) const {
    DWORD mode = 0, received = 0;
    if (GetConsoleMode(input_, &mode)) {
        if (secret) SetConsoleMode(input_, mode & ~ENABLE_ECHO_INPUT);
        std::wstring value(32768, L'\0');
        const auto success = ReadConsoleW(input_, value.data(), static_cast<DWORD>(value.size()), &received, nullptr);
        if (secret) { SetConsoleMode(input_, mode); write("\n"); }
        if (!success || !received) return std::nullopt;
        value.resize(received); while (!value.empty() && (value.back() == L'\r' || value.back() == L'\n')) value.pop_back();
        return utf8(value);
    }
    std::string value; char c = 0;
    while (ReadFile(input_, &c, 1, &received, nullptr) && received) {
        if (c == '\n') return value;
        if (c != '\r') value += c;
        if (value.size() > 32768) throw Error("Input line is too long.");
    }
    return value.empty() ? std::nullopt : std::optional<std::string>(std::move(value));
}
int run_cli(const Startup& options) {
    Console console;
    if (options.command == std::vector<std::string>{"help"}) { console.write(help); return 0; }
    try {
        Application app(options.directory.value_or(default_data_directory()));
        CliAccountIndex indexes;
        app.notify([&console](std::string message,NoticeKind) { console.write(message + "\n"); });
        if (!options.command.empty()) {
            if (options.command[0] == "switch") indexes.capture(project(app.accounts(),"",{}));
            return execute(app, options.command, console, indexes);
        }
        console.banner(app.accounts().size());
        for (;;) {
            app.poll(); console.prompt();
            const auto input = console.line(); if (!input) break;
            const auto arguments = parse_command(*input);
            if (arguments.empty()) continue;
            if (arguments[0] == "exit" || arguments[0] == "quit") break;
            try { execute(app, arguments, console, indexes); }
            catch (const std::exception& error) { console.styled(std::string("Error: ") + error.what() + "\n",Console::Tone::Error); }
        }
        app.flush(); return 0;
    } catch (const std::exception& error) { console.write(std::string("Error: ") + error.what() + "\n"); return 1; }
}
}
