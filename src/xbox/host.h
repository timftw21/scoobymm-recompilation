#pragma once
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>

// Host services behind the shared core. Windows implements them with Win32 and
// BCrypt (host_windows.cpp); Linux with POSIX, ucontext and OpenSSL
// (host_posix.cpp). Neither loads a compatibility layer.
namespace xbox_native::host {
std::filesystem::path executable_path();
std::uint32_t process_id();
void random_bytes(void* output, std::size_t size);
// FILETIME ticks (100 ns since 1601-01-01 UTC).
std::uint64_t file_time_now();
std::uint64_t file_write_time(const std::filesystem::path&);
struct UtcFields { std::uint16_t year, month, weekday, day, hour, minute, second, millisecond; };
std::optional<UtcFields> utc_fields(std::uint64_t file_time);
void sleep_milliseconds(unsigned);
// Replaces target with pending, flushing it first. Windows waits briefly for
// another program that has either file open. Throws std::system_error.
void replace_file(const std::filesystem::path& pending, const std::filesystem::path& target);
// Holds an exclusive lock on a file that disappears with its last holder.
class LockFile {
public:
    LockFile() = default;
    LockFile(const LockFile&) = delete;
    LockFile& operator=(const LockFile&) = delete;
    ~LockFile() { close(); }
    bool open(const std::filesystem::path&);
    void close();
private:
    std::intptr_t handle_ = -1; // A HANDLE on Windows, a file descriptor on POSIX.
    std::filesystem::path path_; // POSIX removes the name when the lock is released.
};
// The Win32 error RtlNtStatusToDosError reports, or nothing when the host has
// no verified mapping for that status.
std::optional<std::uint32_t> dos_error(std::uint32_t status);
// Starts another program and returns without waiting for it. On POSIX each
// "NAME=value" in environment replaces or adds that variable for the child.
void spawn(const std::filesystem::path& program, std::span<const std::string> arguments,
           std::span<const std::string> environment = {});
// True on SteamOS (Steam Deck), which identifies itself in /etc/os-release.
bool steam_deck();

// Guest threads are cooperative fibers. A fiber keeps its own x87 and SSE
// control state, so a thread blocked inside a service cannot change another's.
void* convert_thread_to_fiber();
void convert_fiber_to_thread();
bool thread_is_fiber();
void* current_fiber();
void* create_fiber(std::size_t stack_bytes, void (*entry)(void*), void* argument);
void delete_fiber(void*);
void switch_to_fiber(void*);
}
