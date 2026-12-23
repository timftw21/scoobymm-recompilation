#include "analysis_map.h"
#include "xbox/boot.h"
#include "xbox/file.h"
#include "xbox/game_files.h"
#include "xbox/host.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <Windows.h>
#else
#include <SDL3/SDL_messagebox.h>
#include <unistd.h>
#endif

namespace {
constexpr std::array<std::string_view, 4> dpad_options{
    "--up-at-scanout", "--down-at-scanout", "--left-at-scanout", "--right-at-scanout"
};
constexpr std::array<std::string_view, 3> face_options{
    "--confirm-at-scanout", "--b-at-scanout", "--x-at-scanout"
};

std::filesystem::path path_from(std::string_view text) {
    return std::filesystem::path(std::u8string(text.begin(), text.end()));
}

#ifdef _WIN32
// The game is a windowed program, so starting it opens no console. Command-line
// runs keep their output: redirected handles are inherited, and a run with
// arguments writes to the console it was started from.
bool attach_console(bool arguments) {
    const auto usable = [](DWORD id) {
        const auto handle = GetStdHandle(id);
        return handle && handle != INVALID_HANDLE_VALUE && GetFileType(handle) != FILE_TYPE_UNKNOWN;
    };
    const bool output = usable(STD_OUTPUT_HANDLE);
    bool errors = usable(STD_ERROR_HANDLE);
    if ((!output || !errors) && arguments && AttachConsole(ATTACH_PARENT_PROCESS)) {
        FILE* stream{};
        if (!output) freopen_s(&stream, "CONOUT$", "w", stdout);
        if (!errors) errors = !freopen_s(&stream, "CONOUT$", "w", stderr);
    }
    return errors;
}
#else
// A terminal shows the failure; a launcher click gets a message box instead.
bool attach_console(bool) { return isatty(STDERR_FILENO) != 0; }
#endif

// Without a console, a player still learns why the game could not run.
void report_failure(std::string_view text, bool console, bool hidden) {
    std::cerr << text << '\n';
    if (console || hidden) return;
#ifdef _WIN32
    const auto wide = path_from(xbox_native::utf8_text(text)).wstring();
    MessageBoxW(nullptr, wide.c_str(), L"Scooby-Doo! Mystery Mayhem", MB_OK | MB_ICONERROR);
#else
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Scooby-Doo! Mystery Mayhem", std::string(text).c_str(), nullptr);
#endif
}

std::filesystem::path application_root() {
    const auto directory = xbox_native::host::executable_path().parent_path();
    for (auto candidate = directory;;) {
        if (std::filesystem::is_regular_file(candidate / "knowledge/supported_target.json")) return candidate;
        auto parent = candidate.parent_path();
        if (parent.empty() || candidate == parent) return directory;
        candidate = std::move(parent);
    }
}

// SCOOBYMM_DATA_DIR moves everything a player writes (settings, saves, the save
// identity, the HUD cache, session reports and captures) out of the program's
// folder, which an installed or packaged copy cannot write.
std::optional<std::filesystem::path> data_directory() {
#ifdef _WIN32
    std::array<wchar_t, 32768> value;
    const auto length = GetEnvironmentVariableW(L"SCOOBYMM_DATA_DIR", value.data(), static_cast<DWORD>(value.size()));
    if (!length || length >= value.size()) return {};
    return std::filesystem::absolute(std::filesystem::path(std::wstring_view(value.data(), length)));
#else
    const auto* value = std::getenv("SCOOBYMM_DATA_DIR");
    if (!value || !*value) return {};
    return std::filesystem::absolute(path_from(value));
#endif
}

// The player's media sit beside the settings: data/user and data/local in the
// project folder (as the Windows setup lays them out), or the data folder and
// its local/ folder when SCOOBYMM_DATA_DIR names one.
struct Media {
    std::filesystem::path storage, local;
};

// Takes up a disc image from the media folder when the files settings name are
// missing: the disc settings name, then game.iso, then any .iso or .xiso there.
// A disc that is not the supported release is skipped. Success writes
// default.xbe and the media lines of settings.cfg, as --import-disc does.
// failure receives the last reason a supported disc could not be imported.
bool discover_media(xbox_native::PlayOptions& options, const Media& media, std::string& failure) {
    std::vector<std::filesystem::path> candidates;
    std::error_code error;
    if (std::filesystem::is_regular_file(options.disc, error)) candidates.push_back(options.disc);
    if (std::filesystem::is_directory(media.local, error)) {
        std::vector<std::filesystem::path> found;
        for (const auto& entry : std::filesystem::directory_iterator(media.local, error)) {
            auto extension = xbox_native::path_text(entry.path().extension());
            std::ranges::transform(extension, extension.begin(), [](unsigned char c) { return char(std::tolower(c)); });
            if (entry.is_regular_file(error) && (extension == ".iso" || extension == ".xiso")) found.push_back(entry.path());
        }
        std::ranges::sort(found, [](const auto& a, const auto& b) {
            return std::pair{a.filename() != "game.iso", a} < std::pair{b.filename() != "game.iso", b};
        });
        candidates.insert(candidates.end(), found.begin(), found.end());
    }
    for (const auto& candidate : candidates) {
        try { xbox_native::verified_executable(*xbox_native::open_disc(candidate)); }
        catch (const std::exception&) { continue; }
        xbox_native::GameFilesRequest request;
        request.iso = candidate;
        request.local = media.local;
        request.settings = request.previous_settings = options.storage / "settings.cfg";
        request.xbe_setting = media.local / "default.xbe";
        try { xbox_native::install_game_files(request); }
        catch (const std::exception& error) { failure = error.what(); continue; }
        options.xbe = request.xbe_setting;
        options.disc = std::filesystem::absolute(candidate).lexically_normal();
        return true;
    }
    return false;
}

// --import-disc DISC.xiso [--copy-disc]: verifies the player's disc, extracts
// the supported default.xbe and records both in settings.cfg, so the game
// starts without a file picker. The first import on SteamOS also seeds the
// Steam Deck display settings.
int import_disc(const std::vector<std::string>& args, const Media& media) {
    if (args.size() < 3 || args.size() > 4 || (args.size() == 4 && args[3] != "--copy-disc"))
        throw std::runtime_error("Usage: scoobymm --import-disc DISC.xiso [--copy-disc]");
    const auto settings = media.storage / "settings.cfg";
    if (!std::filesystem::exists(settings) && xbox_native::host::steam_deck()) {
        xbox_native::PlayerSettings seeded;
        seeded.use_steam_deck_defaults();
        std::filesystem::create_directories(media.storage);
        seeded.save(settings);
    }
    xbox_native::GameFilesRequest request;
    request.iso = path_from(args[2]);
    request.local = media.local;
    request.settings = request.previous_settings = settings;
    request.xbe_setting = media.local / "default.xbe";
    request.copied_disc_setting = media.local / "game.iso";
    request.copy_disc = args.size() == 4;
    std::string phase;
    unsigned printed = 101;
    xbox_native::install_game_files(request, [&](unsigned percent, std::string_view text) {
        if (text != phase) { phase = text; printed = 101; std::cout << phase << '\n'; }
        if (phase.starts_with("Copying") && percent / 10 != printed) { printed = percent / 10; std::cout << "  " << percent << "%\n"; }
    });
    std::cout << "Game files ready. Settings: " << xbox_native::path_text(std::filesystem::absolute(settings)) << '\n';
    return 0;
}

// Restart game starts a new copy straight into play, keeping the media paths
// and player options from this command line and leaving out one-shot
// diagnostics, scripted input, reports and the launcher.
void restart(const std::vector<std::string>& args) {
    std::vector<std::string> kept;
    const auto count = args.size();
    std::size_t i = 1;
    if (count > 2 && !args[1].starts_with("--")) {
        kept.push_back(args[1]);
        kept.push_back(args[2]);
        i = 3;
    }
    constexpr std::array<std::string_view, 5> switches{"--fullscreen", "--mute", "--no-vsync", "--widescreen", "--hidden"};
    constexpr std::array<std::string_view, 5> valued{"--refresh-rate", "--storage", "--language", "--frames", "--aspect"};
    for (; i < count; ++i) {
        const std::string_view option = args[i];
        if (std::ranges::find(switches, option) != switches.end()) kept.push_back(args[i]);
        else if (std::ranges::find(valued, option) != valued.end() && i + 1 < count) {
            kept.push_back(args[i]);
            kept.push_back(args[++i]);
        }
    }
    kept.push_back("--play");
    auto program = xbox_native::host::executable_path();
    std::vector<std::string> environment;
#ifndef _WIN32
    // An AppImage's program lives in a mount that disappears when this copy
    // exits, so start the AppImage file again: the new copy gets its own mount
    // and runs AppRun, which sets its environment up afresh.
    if (const char* image = std::getenv("APPIMAGE"); image && *image && std::filesystem::is_regular_file(image)) {
        program = image;
        if (const char* directory = std::getenv("APPDIR"); directory && std::string_view(directory).contains("/appimage_extracted_"))
            environment.push_back("APPIMAGE_EXTRACT_AND_RUN=1"); // This copy came from --appimage-extract-and-run.
        // Our own copy of the bundled libraries must not outlive our mount in the child's search path.
        if (const char* paths = std::getenv("LD_LIBRARY_PATH"); paths && std::getenv("APPDIR")) {
            const std::string prefix = std::string(std::getenv("APPDIR")) + '/';
            std::string rest;
            for (std::size_t at = 0; at <= std::string_view(paths).size();) {
                auto end = std::string_view(paths).find(':', at);
                if (end == std::string_view::npos) end = std::string_view(paths).size();
                const auto item = std::string_view(paths).substr(at, end - at);
                if (!item.empty() && !item.starts_with(prefix)) rest += (rest.empty() ? "" : ":") + std::string(item);
                at = end + 1;
            }
            environment.push_back("LD_LIBRARY_PATH=" + rest);
        }
    }
#endif
    xbox_native::host::spawn(program, kept, environment);
}

void usage() {
    std::cout << "scoobymm [DEFAULT.xbe DISC.xiso] [--fullscreen] [--mute] [--no-vsync]\n"
                 "  Omit both media paths to use this project's verified Xbox files.\n"
                 "  --settings           Open settings before play (default with no arguments)\n"
                 "  --play               Start playing without opening settings first\n"
                 "  --refresh-rate HZ    Rendering cap, or 0 for unlimited\n"
                 "  --refresh-at-scanout N HZ   Change the cap at a repeatable benchmark boundary\n"
                 "  --aspect 4:3|16:9|16:10|21:9   Display shape. Wider shapes extend the scene at its sides\n"
                 "  --widescreen         Same as --aspect 16:9\n"
                 "  --shader-cache DIR   Accepted for compatibility. Player shaders are embedded.\n"
                 "  --storage DIR        Playtest save directory (default data/user)\n"
                 "  --language en|fr|de   Xbox game language\n"
                 "  --report JSON        New session report\n"
                 "  --frame PNG [--frame-index N]   Save a scanout\n"
                 "  --capture-frame DIR [--capture-at N]   Request an F8 capture after scanout N\n"
                 "  --performance DIR [--performance-at N] [--performance-frames N]\n"
                 "                       Record F9 diagnostics after scanout N\n"
                 "  --hidden --frames N   Bounded run with a hidden window\n"
                 "  --start-at-scanout N, --confirm-at-scanout N, --b-at-scanout N, --x-at-scanout N   Script button input\n"
                 "  --up-at-scanout N, --down-at-scanout N, --left-at-scanout N, --right-at-scanout N   Script D-pad input\n"
                 "  --stick-at-scanout N FRAMES X Y   Hold the left stick at signed Xbox coordinates\n"
                 "  --restart-at-scanout N   Request Restart game at that scanout (for testing)\n"
                 "  --import-disc DISC.xiso [--copy-disc]   Verify the disc, extract default.xbe and record both in\n"
                 "                       settings.cfg, then exit. --copy-disc keeps a copy of the image with the game.\n"
                 "SCOOBYMM_DATA_DIR      Folder for settings, saves, the HUD cache, logs and captures, with the\n"
                 "                       game files in its local/ folder (default data/user and data/local, build/ beside the program)\n"
                 "A disc image (.iso or .xiso) placed in the local/ folder is imported on the next start.\n"
                 "Keyboard: Enter to start, Space to confirm, Left Shift to go back,\n"
                 "arrows for the D-pad, W/A/S/D for the left stick.\n"
                 "Escape, the controller Guide button, or Back and Start together open settings, where Exit game quits.\n"
                 "F8 captures a frame. F9 starts or stops performance recording (60 seconds maximum).\n";
}

int run(const std::vector<std::string>& args) {
    const int argc = static_cast<int>(args.size());
    const bool console = attach_console(argc > 1);
    const bool hidden = std::ranges::find(args.begin() + 1, args.end(), "--hidden") != args.end();
    if (argc == 2 && args[1] == "--help") { usage(); return 0; }
    try {
        xbox_native::PlayOptions options;
        const auto root = application_root();
        const auto data = data_directory();
        const Media media{data ? *data : root / "data/user", data ? *data / "local" : root / "data/local"};
        if (argc > 1 && args[1] == "--import-disc") {
            // A command-line action: the terminal shows a failure, never a message box.
            try { return import_disc(args, media); }
            catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
        }
        options.launcher = argc == 1;
        int next = 1;
        if (argc > 1 && !args[1].starts_with("--")) {
            if (argc < 3 || args[2].starts_with("--")) {
                throw std::runtime_error("Provide both media paths or omit both");
            }
            options.xbe = path_from(args[1]);
            options.disc = path_from(args[2]);
            next = 3;
        } else {
            options.xbe = media.local / "default.xbe";
            options.disc = data ? media.local / "game.iso"
                                : root / "Scooby-Doo! Mystery Mayhem/Scooby-Doo! Mystery Mayhem (USA, Europe) (En,Fr,De).xiso.iso";
        }
        options.storage = media.storage;
        bool set_fullscreen = false, set_mute = false, set_no_vsync = false;
        std::optional<xbox_native::AspectRatio> aspect;
        std::optional<int> refresh;
        std::filesystem::path report_path;
        bool explicit_frame_index = false, capture_at = false, performance_at = false;
        for (int i=next;i<argc;++i) {
            const std::string_view option = args[i];
            const auto argument = [&] {
                if (++i == argc || args[i].starts_with("--")) {
                    throw std::runtime_error("A play option is missing its value");
                }
                return args[i];
            };
            const auto nonzero = [&] {
                const auto value = analysis_map::number(argument());
                if (!value) throw std::runtime_error("A scanout or frame count must be positive");
                return value;
            };
            const auto pulse = [&](auto& list) {
                if (list.size() == 32) throw std::runtime_error("Specify at most 32 pulses per button");
                list.push_back(nonzero());
            };
            const auto axis = [&] {
                const auto text = argument();
                std::int16_t value{};
                const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
                if (error != std::errc{} || end != text.data() + text.size())
                    throw std::runtime_error("Stick coordinates must be signed 16-bit integers");
                return value;
            };
            const auto rate = [&] {
                const auto n = analysis_map::number(argument());
                if (n > 1000) throw std::runtime_error("Choose a refresh rate between 0 and 1000 Hz");
                return static_cast<int>(n);
            };
            if (option == "--fullscreen") set_fullscreen = true;
            else if (option == "--mute") set_mute = true;
            else if (option == "--no-vsync") set_no_vsync = true;
            else if (option == "--widescreen") aspect = xbox_native::AspectRatio::wide;
            else if (option == "--aspect") {
                using xbox_native::aspect_shapes;
                const auto name = argument();
                const auto found = std::ranges::find(aspect_shapes, std::string_view(name), &xbox_native::AspectShape::name);
                if (found == aspect_shapes.end()) throw std::runtime_error("Choose an aspect ratio of 4:3, 16:9, 16:10 or 21:9");
                aspect = xbox_native::AspectRatio(found - aspect_shapes.begin());
            }
            else if (option == "--settings") options.launcher = true;
            else if (option == "--play") {} // Any option already skips the launcher.
            else if (option == "--refresh-rate") refresh = rate();
            else if (option == "--refresh-at-scanout") {
                options.refresh_at = nonzero();
                options.scripted_rate = rate();
            }
            else if (option == "--restart-at-scanout") options.restart_at = nonzero();
            else if (option == "--hidden") options.hidden = true;
            else if (option == "--frames") options.frames = nonzero();
            else if (option == "--shader-cache") (void)argument();
            else if (option == "--storage") options.storage = path_from(argument());
            else if (option == "--language") options.language = xbox_native::xbox_language(argument());
            else if (option == "--report") report_path = path_from(argument());
            else if (option == "--frame") options.capture = path_from(argument());
            else if (option == "--frame-index") { options.capture_index = nonzero(); explicit_frame_index = true; }
            else if (option == "--capture-frame") options.diagnostics.frame = path_from(argument());
            else if (option == "--capture-at") { options.diagnostics.capture_at = nonzero(); capture_at = true; }
            else if (option == "--performance") options.diagnostics.performance = path_from(argument());
            else if (option == "--performance-at") { options.diagnostics.performance_at = nonzero(); performance_at = true; }
            else if (option == "--performance-frames") options.diagnostics.performance_frames = nonzero();
            else if (option == "--start-at-scanout") pulse(options.input.start);
            else if (option == "--stick-at-scanout") {
                if (options.input.stick.size() == 32) throw std::runtime_error("Specify at most 32 stick inputs");
                options.input.stick.push_back({nonzero(), nonzero(), axis(), axis()});
            } else if (const auto button = std::ranges::find(face_options, option); button != face_options.end()) {
                pulse(options.input.face[button - face_options.begin()]);
            } else if (const auto direction = std::ranges::find(dpad_options, option); direction != dpad_options.end()) {
                pulse(options.input.dpad[direction - dpad_options.begin()]);
            } else throw std::runtime_error("Unknown play option: " + std::string(option));
        }
        const auto explicit_xbe = options.xbe, explicit_disc = options.disc;
        const auto settings_file = options.storage / "settings.cfg";
        const bool first_run = !std::filesystem::exists(settings_file);
        try { options.load(settings_file); }
        catch (const std::exception& error) {
            if (options.hidden) throw;
            options.settings_error = error.what();
            options.launcher = true;
        }
        if (next > 1) { options.xbe = explicit_xbe; options.disc = explicit_disc; }
        // A first start on SteamOS seeds the Steam Deck display settings. Scripted runs are left alone.
        if (first_run && !options.hidden && xbox_native::host::steam_deck()) {
            options.use_steam_deck_defaults();
            try { options.save(settings_file); }
            catch (const std::exception& error) { options.settings_error = error.what(); options.launcher = true; }
        }
        // Without media paths on the command line, take up a disc image placed in the data folder.
        const auto present = [&] {
            std::error_code error;
            return std::filesystem::is_regular_file(options.xbe, error) && std::filesystem::is_regular_file(options.disc, error);
        };
        if (std::string failure; next == 1 && !present()) {
            if (discover_media(options, media, failure)) std::cout << "Using the game files in " << xbox_native::path_text(media.local) << '\n';
            else if (!failure.empty()) {
                if (options.hidden) throw std::runtime_error(failure);
                options.settings_error += (options.settings_error.empty() ? "" : "\n") + failure;
                options.launcher = true;
            }
        }
        // With verified game files, a Steam Deck starts playing: Game Mode has no pointer to press Play with.
        if (argc == 1 && options.launcher && options.settings_error.empty() && xbox_native::host::steam_deck()) {
            try { options.validate_media(); options.launcher = false; } catch (const std::exception&) {}
        }
        if (set_fullscreen) options.fullscreen = true;
        if (set_mute) options.muted = true;
        if (set_no_vsync) options.vsync = false;
        if (aspect) options.aspect = *aspect;
        if (refresh) options.refresh_rate = *refresh;
        if (options.hidden && options.launcher) throw std::runtime_error("The interactive launcher requires a visible window");
        if (explicit_frame_index && options.capture.empty()) throw std::runtime_error("Frame index requires --frame");
        if (capture_at && options.diagnostics.frame.empty()) throw std::runtime_error("--capture-at requires --capture-frame");
        if ((performance_at || options.diagnostics.performance_frames) && options.diagnostics.performance.empty())
            throw std::runtime_error("Performance timing options require --performance");
        if (!options.diagnostics.frame.empty() && !options.diagnostics.performance.empty() &&
            std::filesystem::weakly_canonical(std::filesystem::absolute(options.diagnostics.frame)) ==
            std::filesystem::weakly_canonical(std::filesystem::absolute(options.diagnostics.performance)))
            throw std::runtime_error("Frame and performance captures require separate directories");
        for (const auto& directory : {options.diagnostics.frame, options.diagnostics.performance}) {
            if (!directory.empty() && std::filesystem::exists(directory))
                throw std::runtime_error("Diagnostic output must be a new directory");
        }
        if (!options.capture.empty() && (options.capture.extension() != ".png" || std::filesystem::exists(options.capture))) {
            throw std::runtime_error("Frame output must be a new PNG file");
        }
        // Reports and captures sit under the player-data folder, else under build/ beside the program.
        const auto reports = data ? *data / "logs" : root / "build/logs";
        if (report_path.empty()) {
            const auto started = std::chrono::system_clock::now().time_since_epoch().count();
            report_path = reports / std::format("playtest-{}.json", started);
            std::filesystem::create_directories(report_path.parent_path());
        }
        std::ofstream report(report_path, std::ios::binary | std::ios::noreplace);
        if (!report) throw std::runtime_error("Play session report must be a new file in an existing directory");
        options.diagnostics.root = data ? *data / "captures" : (root.empty() ? application_root() : root) / "build/captures";
        options.diagnostics.session_report = std::filesystem::absolute(report_path);
        std::cout << "Session report " << xbox_native::path_text(std::filesystem::absolute(report_path)) << '\n';
        int code;
        try {
            code = xbox_native::play_game(options, report);
        } catch (const std::exception& error) {
            report << "{\"status\":\"startup_error\",\"reason\":" << xbox_native::json(error.what()) << "}\n";
            throw;
        }
        report.flush();
        if (!report) throw std::runtime_error("Cannot write the play session report");
        if (code) report_failure("The game stopped. See the session report for the guest address and reason:\n" +
                         xbox_native::path_text(std::filesystem::absolute(report_path)), console, hidden);
        else if (options.restart) restart(args);
        return code;
    } catch (const std::exception& error) {
        report_failure(error.what(), console, hidden);
        return 1;
    }
}
}

#ifdef _WIN32
int wmain(int argc, wchar_t* argv[]) {
    std::vector<std::string> args;
    for (int i = 0; i < argc; ++i) {
        const auto text = std::filesystem::path(argv[i]).u8string();
        args.emplace_back(text.begin(), text.end());
    }
    return run(args);
}
#else
int main(int argc, char* argv[]) {
    return run(std::vector<std::string>(argv, argv + argc));
}
#endif
