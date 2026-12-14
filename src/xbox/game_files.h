#pragma once
#include "disc.h"
#include <functional>
#include <memory>
#include <string_view>

// Turns the player's XISO into the files the game runs from: the verified
// default.xbe, optionally a copy of the disc image, and the media lines of
// settings.cfg. The Windows setup, the Linux --import-disc option and the
// automatic discovery of a disc in the data folder all use this code.
namespace xbox_native {
using InstallProgress = std::function<void(unsigned percent, std::string_view phase)>;

struct GameFilesRequest {
    std::filesystem::path iso;
    std::filesystem::path local;               // Receives default.xbe and, when copying, game.iso.
    std::filesystem::path settings;            // Receives the new settings file.
    std::filesystem::path previous_settings;   // Preferences kept from here, when it exists.
    std::filesystem::path xbe_setting;         // Where settings say default.xbe will be.
    std::filesystem::path copied_disc_setting; // Where settings say the copied disc will be.
    bool copy_disc = false;
};

std::unique_ptr<Disc> open_disc(const std::filesystem::path&);
// Names owned by the renderer in the user's HUD cache directory.
bool hud_cache_file(const std::filesystem::path&);
// The one executable this build translates (knowledge/supported_target.json).
DiscEntry verified_executable(Disc&);
// Throws with a message a player can act on. The calls report through progress
// and cancellation, which throws to stop.
void install_game_files(const GameFilesRequest&, const InstallProgress& progress = {},
                        const std::function<void()>& cancellation = {});
}
