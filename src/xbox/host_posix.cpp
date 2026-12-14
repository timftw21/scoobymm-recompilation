#include "host.h"
#include "nt_status.h"
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdlib>
#include <fstream>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <system_error>
#include <vector>
#include <fcntl.h>
#include <openssl/rand.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <ucontext.h>
#include <unistd.h>

extern char** environ;

namespace xbox_native::host {
namespace {
constexpr std::int64_t filetime_epoch = 11644473600LL; // 1601-01-01 to 1970-01-01 in seconds.
std::uint64_t file_time(timespec value) {
    return (std::uint64_t(value.tv_sec) + filetime_epoch) * 10000000 + std::uint64_t(value.tv_nsec) / 100;
}
[[noreturn]] void fail(const char* operation) { throw std::system_error(errno, std::generic_category(), operation); }

// Each fiber keeps its x87 and SSE state, like FIBER_FLAG_FLOAT_SWITCH.
struct Fiber {
    ucontext_t context{};
    alignas(16) std::array<std::byte, 512> floating{};
    void* stack = nullptr;
    std::size_t size = 0;
    void (*entry)(void*) = nullptr;
    void* argument = nullptr;
    ~Fiber() { if (stack) munmap(stack, size); }
};
thread_local Fiber* current = nullptr;
void fiber_entry() {
    auto* fiber = current;
    fiber->entry(fiber->argument);
    std::terminate(); // A guest thread must switch back to the scheduler instead of returning.
}
}

std::filesystem::path executable_path() {
    std::array<char, 32768> path{};
    const auto length = readlink("/proc/self/exe", path.data(), path.size());
    if (length < 0 || std::size_t(length) == path.size()) throw std::runtime_error("Cannot locate the executable");
    return std::string(path.data(), std::size_t(length));
}
std::uint32_t process_id() { return std::uint32_t(getpid()); }
void random_bytes(void* output, std::size_t size) {
    if (size > INT_MAX || RAND_bytes(static_cast<unsigned char*>(output), static_cast<int>(size)) != 1)
        throw std::runtime_error("Native random source failed");
}
std::uint64_t file_time_now() {
    timespec now{};
    clock_gettime(CLOCK_REALTIME, &now);
    return file_time(now);
}
std::uint64_t file_write_time(const std::filesystem::path& path) {
    struct stat status{};
    if (stat(path.c_str(), &status)) fail("Reading file times");
    return file_time(status.st_mtim);
}
std::optional<UtcFields> utc_fields(std::uint64_t ticks) {
    using namespace std::chrono;
    if (ticks > std::uint64_t(INT64_MAX)) return {};
    const sys_time<milliseconds> time{milliseconds(std::int64_t(ticks / 10000) - filetime_epoch * 1000)};
    const sys_days day = floor<days>(time);
    const year_month_day date{day};
    const hh_mm_ss<milliseconds> clock{time - day};
    return UtcFields{std::uint16_t(int(date.year())), std::uint16_t(unsigned(date.month())), std::uint16_t(weekday{day}.c_encoding()),
                     std::uint16_t(unsigned(date.day())), std::uint16_t(clock.hours().count()), std::uint16_t(clock.minutes().count()),
                     std::uint16_t(clock.seconds().count()), std::uint16_t(clock.subseconds().count())};
}
void sleep_milliseconds(unsigned milliseconds) {
    timespec duration{time_t(milliseconds / 1000), long(milliseconds % 1000) * 1000000};
    while (nanosleep(&duration, &duration) && errno == EINTR) {}
}
void replace_file(const std::filesystem::path& pending, const std::filesystem::path& target) {
    const auto descriptor = open(pending.c_str(), O_RDONLY | O_CLOEXEC);
    if (descriptor < 0) fail("Opening the pending file");
    const bool flushed = !fsync(descriptor);
    const auto flush_error = errno;
    close(descriptor);
    if (!flushed) throw std::system_error(flush_error, std::generic_category(), "Flushing the pending file");
    if (rename(pending.c_str(), target.c_str())) fail("Replacing the file");
    // Make the new name durable too.
    const auto parent = target.has_parent_path() ? target.parent_path() : std::filesystem::path(".");
    if (const auto directory = open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC); directory >= 0) {
        fsync(directory);
        close(directory);
    }
}
bool LockFile::open(const std::filesystem::path& path) {
    close();
    // The holder unlinks the name before it lets go. A copy that opened the old
    // file meanwhile would lock a deleted inode, so lock again unless the name
    // still refers to the file this descriptor holds.
    for (int attempt = 0; attempt < 16; ++attempt) {
        const auto descriptor = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (descriptor < 0) return false;
        if (flock(descriptor, LOCK_EX | LOCK_NB)) {
            ::close(descriptor);
            return false;
        }
        struct stat held{}, named{};
        if (!fstat(descriptor, &held) && S_ISREG(held.st_mode) && !held.st_size &&
            !lstat(path.c_str(), &named) && held.st_dev == named.st_dev && held.st_ino == named.st_ino) {
            handle_ = descriptor;
            path_ = path;
            return true;
        }
        ::close(descriptor);
    }
    return false;
}
void LockFile::close() {
    if (handle_ < 0) return;
    // A pathname may be replaced while we hold the original inode.
    struct stat held{}, named{};
    if (!fstat(static_cast<int>(handle_), &held) && !held.st_size && !lstat(path_.c_str(), &named) &&
        held.st_dev == named.st_dev && held.st_ino == named.st_ino) unlink(path_.c_str());
    ::close(static_cast<int>(handle_));
    handle_ = -1;
    path_.clear();
}
std::optional<std::uint32_t> dos_error(std::uint32_t status) { return nt_status_to_dos_error(status); }
void spawn(const std::filesystem::path& program, std::span<const std::string> arguments,
           std::span<const std::string> environment) {
    std::vector<std::string> storage{program.string()};
    storage.insert(storage.end(), arguments.begin(), arguments.end());
    std::vector<char*> argv;
    for (auto& argument : storage) argv.push_back(argument.data());
    argv.push_back(nullptr);
    std::vector<std::string> variables;
    const auto named = [](const std::string& entry) { return entry.substr(0, entry.find('=')); };
    for (char** entry = environ; entry && *entry; ++entry) {
        const std::string text = *entry;
        if (std::ranges::none_of(environment, [&](const auto& change) { return named(change) == named(text); })) variables.push_back(text);
    }
    variables.insert(variables.end(), environment.begin(), environment.end());
    std::vector<char*> envp;
    for (auto& variable : variables) envp.push_back(variable.data());
    envp.push_back(nullptr);
    pid_t child{};
    posix_spawn_file_actions_t actions;
    auto error = posix_spawn_file_actions_init(&actions);
    if (error) throw std::system_error(error, std::generic_category(), "Preparing to restart the game");
#ifdef __linux__
    // The new copy keeps only the standard streams. An AppImage's runtime leaves a
    // descriptor on its mount point open, and a copy that inherited it would keep that
    // mount busy for as long as the new copy runs.
    error = posix_spawn_file_actions_addclosefrom_np(&actions, 3);
#endif
    if (!error) error = posix_spawn(&child, program.c_str(), &actions, nullptr, argv.data(), envp.data());
    posix_spawn_file_actions_destroy(&actions);
    if (error) throw std::system_error(error, std::generic_category(), "Restarting the game");
}
bool steam_deck() {
    std::ifstream input("/etc/os-release");
    std::string line;
    while (std::getline(input, line)) {
        if (!line.starts_with("ID=")) continue;
        auto id = std::string_view(line).substr(3);
        if (id.size() >= 2 && (id.front() == '"' || id.front() == '\'') && id.back() == id.front()) id = id.substr(1, id.size() - 2);
        return id == "steamos";
    }
    return false;
}

void* convert_thread_to_fiber() {
    if (current) return nullptr;
    current = new Fiber;
    __asm__ volatile("fxsave64 %0" : "=m"(current->floating));
    return current;
}
void convert_fiber_to_thread() {
    if (!current || current->stack) return;
    delete current;
    current = nullptr;
}
bool thread_is_fiber() { return current != nullptr; }
void* current_fiber() { return current; }
void* create_fiber(std::size_t bytes, void (*entry)(void*), void* argument) {
    auto fiber = std::make_unique<Fiber>();
    const auto page = std::size_t(sysconf(_SC_PAGESIZE));
    bytes = (bytes + page - 1) & ~(page - 1);
    // Guard pages at both ends catch an overflowing guest stack.
    fiber->size = bytes + 2 * page;
    fiber->stack = mmap(nullptr, fiber->size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (fiber->stack == MAP_FAILED) {
        fiber->stack = nullptr;
        return nullptr;
    }
    auto* usable = static_cast<std::byte*>(fiber->stack) + page;
    if (mprotect(usable, bytes, PROT_READ | PROT_WRITE) || getcontext(&fiber->context)) return nullptr;
    fiber->context.uc_stack = {usable, 0, bytes};
    fiber->entry = entry;
    fiber->argument = argument;
    __asm__ volatile("fxsave64 %0" : "=m"(fiber->floating));
    makecontext(&fiber->context, fiber_entry, 0);
    return fiber.release();
}
void delete_fiber(void* fiber) { delete static_cast<Fiber*>(fiber); }
void switch_to_fiber(void* target) {
    auto* previous = current;
    auto* next = static_cast<Fiber*>(target);
    __asm__ volatile("fxsave64 %0" : "=m"(previous->floating));
    current = next;
    if (swapcontext(&previous->context, &next->context)) std::terminate();
    __asm__ volatile("fxrstor64 %0" : : "m"(previous->floating));
}
}
