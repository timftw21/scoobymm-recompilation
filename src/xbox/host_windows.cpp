#include "host.h"
#include <array>
#include <bit>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>
#include <Windows.h>
#include <bcrypt.h>

namespace xbox_native::host {
namespace {
[[noreturn]] void fail(const char* operation) {
    throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), operation);
}
std::wstring wide(const std::string& text) {
    return std::filesystem::path(std::u8string(text.begin(), text.end())).wstring();
}
// Appends one argument with the quoting CommandLineToArgvW reverses.
void append_argument(std::wstring& line, std::wstring_view argument) {
    if (!line.empty()) line += L' ';
    line += L'"';
    std::size_t slashes = 0;
    for (const wchar_t ch : argument) {
        if (ch == L'\\') { ++slashes; continue; }
        line.append(ch == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        slashes = 0;
        line += ch;
    }
    line.append(slashes * 2, L'\\');
    line += L'"';
}
// Backup, sync and antivirus programs hold a new or changed file for a moment.
template<class Operation> void retry(const char* name, Operation operation) {
    for (unsigned attempt = 0; !operation(); ++attempt) {
        const auto error = GetLastError();
        if (attempt == 10 || (error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION))
            throw std::system_error(static_cast<int>(error), std::system_category(), name);
        Sleep(20);
    }
}
std::uint64_t ticks(FILETIME value) { return (std::uint64_t{value.dwHighDateTime} << 32) | value.dwLowDateTime; }
}

std::filesystem::path executable_path() {
    std::array<wchar_t, 32768> path;
    const auto length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (!length || length == path.size()) throw std::runtime_error("Cannot locate the executable");
    return std::filesystem::path(std::wstring_view(path.data(), length));
}
std::uint32_t process_id() { return GetCurrentProcessId(); }
void random_bytes(void* output, std::size_t size) {
    if (BCryptGenRandom(nullptr, static_cast<PUCHAR>(output), static_cast<ULONG>(size), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
        throw std::runtime_error("Native random source failed");
}
std::uint64_t file_time_now() {
    FILETIME now;
    GetSystemTimePreciseAsFileTime(&now);
    return ticks(now);
}
std::uint64_t file_write_time(const std::filesystem::path& path) {
    WIN32_FILE_ATTRIBUTE_DATA attributes{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attributes)) fail("Reading file times");
    return ticks(attributes.ftLastWriteTime);
}
std::optional<UtcFields> utc_fields(std::uint64_t time) {
    const FILETIME value{static_cast<DWORD>(time), static_cast<DWORD>(time >> 32)};
    SYSTEMTIME fields{};
    if (!FileTimeToSystemTime(&value, &fields)) return {};
    return UtcFields{fields.wYear, fields.wMonth, fields.wDayOfWeek, fields.wDay, fields.wHour, fields.wMinute,
                     fields.wSecond, fields.wMilliseconds};
}
void sleep_milliseconds(unsigned milliseconds) { Sleep(milliseconds); }
void replace_file(const std::filesystem::path& pending, const std::filesystem::path& target) {
    // A renamed file's contents can still be in the cache, so write them out first.
    HANDLE file = INVALID_HANDLE_VALUE;
    retry("Opening the pending file", [&] {
        file = CreateFileW(pending.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        return file != INVALID_HANDLE_VALUE;
    });
    const bool flushed = FlushFileBuffers(file);
    const auto flush_error = GetLastError();
    CloseHandle(file);
    if (!flushed) throw std::system_error(static_cast<int>(flush_error), std::system_category(), "Flushing the pending file");
    retry("Replacing the file", [&] {
        return MoveFileExW(pending.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
    });
}
bool LockFile::open(const std::filesystem::path& path) {
    close();
    // A power cut leaves an empty file that nobody holds, so take that over.
    // Any other file, folder or link with this name is not ours to delete.
    const auto lock = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, 0, nullptr, OPEN_ALWAYS,
                                  FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (lock == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION held{};
    FILE_DISPOSITION_INFO remove{TRUE};
    if (!GetFileInformationByHandle(lock, &held) || held.nFileSizeHigh || held.nFileSizeLow ||
        (held.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
        !SetFileInformationByHandle(lock, FileDispositionInfo, &remove, sizeof(remove))) {
        CloseHandle(lock);
        return false;
    }
    handle_ = reinterpret_cast<std::intptr_t>(lock);
    return true;
}
void LockFile::close() {
    if (handle_ != -1) CloseHandle(reinterpret_cast<HANDLE>(std::exchange(handle_, -1)));
}
std::optional<std::uint32_t> dos_error(std::uint32_t status) {
    using Convert = ULONG(WINAPI*)(LONG);
    static const auto convert = reinterpret_cast<Convert>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlNtStatusToDosError"));
    if (!convert) return {};
    return convert(std::bit_cast<LONG>(status));
}
bool steam_deck() { return false; }
void spawn(const std::filesystem::path& program, std::span<const std::string> arguments, std::span<const std::string>) {
    std::wstring line;
    append_argument(line, program.wstring());
    for (const auto& argument : arguments) append_argument(line, wide(argument));
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    auto path = program.wstring();
    if (!CreateProcessW(path.data(), line.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED, nullptr, nullptr, &startup, &process))
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "Restarting the game");
    // The calling window is already gone, so Windows would open the new one
    // behind the foreground app, without keyboard focus. The player's click on
    // Restart lets this process pass its foreground right on.
    AllowSetForegroundWindow(process.dwProcessId);
    ResumeThread(process.hThread);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
}

void* convert_thread_to_fiber() { return ConvertThreadToFiberEx(nullptr, FIBER_FLAG_FLOAT_SWITCH); }
void convert_fiber_to_thread() { ConvertFiberToThread(); }
bool thread_is_fiber() { return IsThreadAFiber(); }
void* current_fiber() { return GetCurrentFiber(); }
void* create_fiber(std::size_t stack_bytes, void (*entry)(void*), void* argument) {
    return CreateFiberEx(0, stack_bytes, FIBER_FLAG_FLOAT_SWITCH, entry, argument);
}
void delete_fiber(void* fiber) { DeleteFiber(fiber); }
void switch_to_fiber(void* fiber) { SwitchToFiber(fiber); }
}
