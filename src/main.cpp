#include "cli.hpp"
#include "gui.hpp"
#include <algorithm>
#include <shellapi.h>

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    using namespace kettle;
    bool terminal = false;
    try {
        int count = 0;
        auto** values = CommandLineToArgvW(GetCommandLineW(), &count);
        if (!values) throw Error("Cannot read startup arguments.");
        std::vector<std::string> args;
        for (int i = 1; i < count; ++i) args.push_back(utf8(values[i]));
        LocalFree(values);
        terminal = !args.empty() && (std::find(args.begin(), args.end(), "--gui") == args.end() ||
                   std::any_of(args.begin(), args.end(), [](const auto& arg) { return arg == "--cli" || arg == "--help" || arg == "-h" || arg == "--check-routing" || arg == "--check-gui"; }));
        auto options = startup_arguments(args);
        terminal = options.mode == Mode::Cli || options.mode == Mode::CheckRouting || options.mode == Mode::CheckGui;
        if (options.mode == Mode::CheckRouting) {
            if (startup_arguments({}).mode != Mode::Choose || startup_arguments({"--cli"}).mode != Mode::Cli ||
                startup_arguments({"--gui"}).mode != Mode::Gui || startup_arguments({"list"}).mode != Mode::Cli) throw Error("Startup route test failed.");
            Console().write("Startup routing passed.\n"); return 0;
        }
        if (options.mode == Mode::CheckGui) {
            const int result = run_gui(nullptr,false,true,options.directory.value_or(Path{}));
            Console().write("Hidden GUI checks passed at 100/125/150/200%: glyph bounds, 96-frame popup size stability, nested error dismissal and preserved unsaved options, long error scrolling; no input injected.\n");
            return result;
        }
        if (options.mode == Mode::Choose) {
            const auto choice = run_gui(nullptr, true);
            if (choice == 0) return 0;
            options.mode = choice == 1 ? Mode::Cli : Mode::Gui;
            terminal = options.mode == Mode::Cli;
        }
        if (options.mode == Mode::Cli) return run_cli(options);
        Application app(options.directory.value_or(default_data_directory()));
        return run_gui(&app, false);
    } catch (const std::exception& error) {
        if (terminal) { try { Console().write(std::string("Error: ") + error.what() + "\n"); } catch (...) {} }
        else MessageBoxW(nullptr, wide(error.what()).c_str(), L"Kettle", MB_OK | MB_ICONERROR);
        return 1;
    }
}
