#include "game_files.h"
#include "target.h"
#include <algorithm>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace xbox_native {
bool hud_cache_file(const std::filesystem::path& path) {
    const auto name = path_text(path.filename());
    return name.size() == 25 && name.find_first_not_of("0123456789ABCDEF") == 16 &&
           name[16] == '-' && name[17] >= '2' && name[17] <= '4' && name.ends_with("-v2.hud");
}

std::unique_ptr<Disc> open_disc(const std::filesystem::path& path) {
    if (!std::filesystem::is_regular_file(path)) throw std::runtime_error("Choose your Scooby-Doo! Mystery Mayhem disc image file.");
    try { return std::make_unique<Disc>(path); }
    catch (const std::exception& error) {
        throw std::runtime_error(std::string("The selected file is not a readable Xbox XISO image (") + error.what() + ").");
    }
}

DiscEntry verified_executable(Disc& disc) {
    const auto entry = disc.lookup("default.xbe");
    if (!entry || entry->directory || entry->size != target::file_size ||
        !same_digest(disc.file_sha256(*entry, 0, entry->size), target::sha256))
        throw std::runtime_error("Select the supported Xbox release: Scooby-Doo! Mystery Mayhem (USA, Europe) (En,Fr,De).");
    return *entry;
}

namespace {
// Files appear under their final names only once complete, so an interrupted
// import never leaves half of one behind.
struct Partial {
    std::filesystem::path path;
    std::ofstream output;
    bool done = false;
    Partial(const std::filesystem::path& destination, const char* suffix) : path(destination) {
        path += suffix;
        output.open(path, std::ios::binary | std::ios::noreplace);
        // Only a successful exclusive open gives us a file to clean up.
        if (std::error_code ignored; !output) throw std::runtime_error(std::filesystem::exists(path, ignored)
            ? "A file from an unfinished import is in the way: " + path_text(path) + ". If no import is running, delete that file and try again."
            : "Cannot create " + path_text(path));
        output.exceptions(std::ios::failbit | std::ios::badbit);
    }
    void publish(const std::filesystem::path& destination) {
        if (output.is_open()) output.close();
        std::filesystem::rename(path, destination);
        done = true;
    }
    ~Partial() {
        if (done) return;
        output.exceptions(std::ios::goodbit);
        if (output.is_open()) output.close();
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
    }
};
}

void install_game_files(const GameFilesRequest& request, const InstallProgress& progress,
                        const std::function<void()>& cancellation) {
    const auto report = [&](unsigned percent, std::string_view phase) { if (progress) progress(percent, phase); };
    const auto check = [&] { if (cancellation) cancellation(); };
    auto disc = open_disc(request.iso);
    const auto entry = verified_executable(*disc);
    const auto executable = request.local / "default.xbe";
    for (const auto& output : {executable, request.settings}) {
        if (std::filesystem::exists(output) && std::filesystem::equivalent(request.iso, output))
            throw std::runtime_error("The disc image is in the path needed for " + path_text(output.filename()));
    }
    std::filesystem::create_directories(request.local);
    std::filesystem::create_directories(request.settings.parent_path());
    const auto image = request.local / "game.iso";
    report(0, request.copy_disc ? "Copying your game image" : "Preparing game files");
    const bool same_image = std::filesystem::exists(image) && std::filesystem::equivalent(request.iso, image);
    if (request.copy_disc && !same_image) {
        if (std::filesystem::space(request.local).available < disc->size() + entry.size + 16 * 1024 * 1024)
            throw std::runtime_error("There is not enough free space to copy the game image. Choose another folder or keep the image in its current location.");
        Partial copy{image, ".copying"};
        {
            File source(request.iso);
            auto& output = copy.output;
            std::vector<std::byte> buffer(4 * 1024 * 1024);
            unsigned previous = 101;
            for (std::uint64_t offset = 0; offset < source.size();) {
                check();
                const auto count = std::min<std::uint64_t>(buffer.size(), source.size() - offset);
                source.read(offset, std::span(buffer).first(static_cast<std::size_t>(count)));
                output.write(reinterpret_cast<const char*>(buffer.data()), static_cast<std::streamsize>(count));
                offset += count;
                const auto percent = static_cast<unsigned>(offset * 100 / source.size());
                if (percent != previous) { report(percent, "Copying your game image"); previous = percent; }
            }
            output.close();
        }
        check();
        {
            auto copied = open_disc(copy.path);
            verified_executable(*copied);
        }
        copy.publish(image);
    }
    check();
    report(100, "Extracting the game executable");
    {
        Partial extracted{executable, ".extracting"};
        {
            auto& output = extracted.output;
            std::vector<std::byte> buffer(1024 * 1024);
            for (std::uint64_t offset = 0; offset < entry.size;) {
                const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), entry.size - offset));
                disc->read(entry, offset, std::span(buffer).first(count));
                output.write(reinterpret_cast<const char*>(buffer.data()), static_cast<std::streamsize>(count));
                offset += count;
            }
            output.close();
        }
        {
            // Closed before publishing: Windows cannot rename a file that is still open.
            File check_file(extracted.path);
            if (!same_digest(sha256(check_file, 0, check_file.size()), target::sha256))
                throw std::runtime_error("Extracted game executable failed verification.");
        }
        extracted.publish(executable);
    }
    std::string preferences;
    if (std::filesystem::exists(request.previous_settings)) {
        if (std::filesystem::file_size(request.previous_settings) > 256 * 1024)
            throw std::runtime_error("The existing settings.cfg exceeds 256 KiB.");
        std::ifstream input(request.previous_settings, std::ios::binary);
        std::string line;
        if (!input) throw std::runtime_error("Cannot read the retained settings file.");
        while (std::getline(input, line)) {
            if (line.ends_with('\r')) line.pop_back();
            if (!line.empty() && !line.starts_with("xbe=") && !line.starts_with("disc=")) preferences += line + '\n';
        }
        if (!input.eof() || input.bad()) throw std::runtime_error("Cannot finish reading the retained settings file.");
    }
    const auto disc_path = request.copy_disc ? request.copied_disc_setting
                                              : std::filesystem::absolute(request.iso).lexically_normal();
    const auto xbe = path_text(request.xbe_setting), image_path = path_text(disc_path);
    if ((xbe + image_path).find_first_of("\r\n") != std::string::npos)
        throw std::runtime_error("The game-image path contains a line break.");
    const auto text = "xbe=" + xbe + "\ndisc=" + image_path + '\n' + preferences;
    if (text.size() > 256 * 1024) throw std::runtime_error("The updated settings.cfg exceeds 256 KiB.");
    Partial settings{request.settings, ".writing"};
    settings.output << text;
    settings.publish(request.settings);
    report(100, "Game files ready");
}
}
