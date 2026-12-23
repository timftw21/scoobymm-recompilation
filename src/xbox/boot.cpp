#include "boot.h"
#include "compiled_ram.h"
#include "cpu.h"
#include "disc.h"
#include "guest_audio.h"
#include "guest_graphics.h"
#include "host.h"
#include "kernel_names.h"
#include "platform_bindings.h"
#include "logic_exports.h"
#include "kernel_imports.h"
#include "particle_timing.h"
#include "play_diagnostics.h"
#include "play_window.h"
#include "recomp_options.h"
#include "sha1.h"
#include "shaders.h"
#include "unwind.h"
#include "xbe.h"
#include "../analysis_map.h"

#include <algorithm>
#include <cmath>
#include <deque>
#include <exception>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <system_error>
#include <utility>

namespace xbox_native {
namespace {
using Word = std::uint32_t;
constexpr Word guest_base = 0x10000, ram_end = 0x4000000, page = 4096;
constexpr Word kernel_base = 0x80010000, return_address = 0xFFFFFFF0;
constexpr Word physical_base = 0x80000000, physical_first = 0x20000, write_combined_base = 0xF0000000;
constexpr Word audio_register_page = 0xFE801000;
constexpr Word gamepad_type = 0x00144374;
constexpr Word gdt = kernel_base + page, shutdown_list = gdt + 64;
constexpr Word kernel_data_address(Word ordinal) {
    // XePublicKeyData (284 bytes) and IdexChannelObject outgrow the small slots.
    if (ordinal == 355) return kernel_base + 14 * page;
    if (ordinal == 357) return kernel_base + 15 * page;
    return kernel_base + 2 * page + ordinal * 64;
}
constexpr Word game_main = 0x000115D0; // Direct call from the verified XAPI startup at 0x00011C44.
constexpr Word bad_handle = 0xC0000008, bad_parameter = 0xC000000D, no_memory = 0xC0000017;
constexpr Word name_missing = 0xC0000034, name_conflict = 0xC0000035, address_conflict = 0xC0000018;
constexpr Word write_protected = 0xC00000A2, no_disc = 0xC0000013, end_of_file = 0xC0000011;
constexpr Word info_length_mismatch = 0xC0000004, access_denied = 0xC0000022, delete_pending = 0xC0000056;
constexpr Word delete_access = 0x10010000, share_delete = 4;
constexpr Word read_data = 0x90000001, write_data = 0x50000002, append_data = 0x50000004;
Word share_required(Word access) {
    return ((access & (read_data | 0x20000020U)) ? 1U : 0U) |
           ((access & (write_data | append_data)) ? 2U : 0U) |
           ((access & delete_access) ? share_delete : 0U);
}
constexpr Word wait_timeout = 0x00000102;
// The Xbox kernel takes the Win32 page protection values.
constexpr Word page_noaccess = 0x01, page_readonly = 0x02, page_writecopy = 0x08, page_execute = 0x10,
               page_execute_read = 0x20, page_execute_writecopy = 0x80;
constexpr std::string_view cdrom = "\\DEVICE\\CDROM0", disk = "\\DEVICE\\HARDDISK0\\PARTITION1";
constexpr std::string_view disk_prefix = "\\DEVICE\\HARDDISK0\\PARTITION";
constexpr Word cache_partitions = 3, cache_capacity = 128 * 1024 * 1024;
constexpr Word file_limit = 8 * 1024 * 1024;
constexpr Word disk_cluster = 16384, archive_entries = 4096, archive_path_limit = 1024;
constexpr std::uint64_t data_partition_bytes = 0x131F00000ULL;
constexpr std::string_view legacy_save_magic = "SMMSAVE1", save_magic = "SMMSAVE2";
// The boot sequence's movies on the disc: MOVIES\{LEGAL,WBPH,THQPH,A2MPH,
// OPENING}.xmv, with French and German OPENING in MOVIES\FR and MOVIES\DE.
// Episode, demo, trailer and extra movies are elsewhere or named otherwise.
bool boot_movie(std::string_view relative) {
    for (const auto folder : {"MOVIES\\", "MOVIES\\FR\\", "MOVIES\\DE\\"}) {
        if (!relative.starts_with(folder)) continue;
        const auto name = relative.substr(std::string_view(folder).size());
        for (const auto movie : {"LEGAL.XMV", "WBPH.XMV", "THQPH.XMV", "A2MPH.XMV", "OPENING.XMV"})
            if (name == movie) return true;
    }
    return false;
}

bool persistent_path(std::string_view path) {
    return path.starts_with("\\DEVICE\\HARDDISK0\\PARTITION1\\UDATA\\") ||
           path.starts_with("\\DEVICE\\HARDDISK0\\PARTITION1\\TDATA\\");
}

bool directory_match(std::string_view pattern, std::string_view name) {
    if (pattern == "*.*") pattern = "*";
    std::size_t p=0, n=0, star=std::string_view::npos, retry=0;
    while (n < name.size()) {
        if (p < pattern.size() && (pattern[p] == '?' || pattern[p] == name[n])) { ++p; ++n; }
        else if (p < pattern.size() && pattern[p] == '*') { star=p++; retry=n; }
        else if (star != std::string_view::npos) { p=star+1; n=++retry; }
        else return false;
    }
    return pattern.substr(p).find_first_not_of('*') == std::string_view::npos;
}

struct ThreadExit { Word status; };
struct KernelStop {
    unsigned ordinal;
    Word address;
    std::string reason;
};
struct DeviceStop { Word address, width; bool write; };
class OfflineBoot;
struct Thread {
    OfflineBoot* boot{};
    void* fiber{};
    Word id, object, routine, system, exit_status{};
    Word stack_bytes{}, waiters{};
    bool suspended{}, started{}, exited{}, returned{};
    Cpu cpu;
    std::function<bool()> wake;
    std::uint64_t deadline{UINT64_MAX};
};
struct Timer { std::uint64_t due; Word dpc; };
struct Event { std::string name; bool auto_reset, signaled; };
struct ModuleInstance {
    const CompiledModule* module;
    Word base, owner;
    std::span<const LogicAbiCall> abi;
    std::span<const LogicPassedInterface> arguments;
    std::span<const LogicHandler> handlers;
    bool contains(Word pc) const { return pc>=base && pc-base<module->code_hex.size()/2; }
};
struct FileTimes {
    std::uint64_t created{}, accessed{}, written{}, changed{};
};
static_assert(sizeof(FileTimes) == 32);
struct DirectoryItem {
    std::string name;
    Word size, allocation;
    bool directory;
    FileTimes times;
};
struct OpenFile {
    std::string path;
    std::optional<DiscEntry> disc_entry;
    Word access{}, share{};
    std::uint64_t offset{};
    bool directory{};
    bool raw{};
    bool synchronous{};
    bool modified{};
    bool delete_on_close{};
    std::vector<DirectoryItem> listing{};
    std::size_t listing_position{};
    bool listing_loaded{};
    std::shared_ptr<const std::vector<std::byte>> overlay{}; // Host contents for a disc file.
    std::optional<std::uint64_t> position(std::uint64_t requested, bool writing, std::uint64_t eof) const {
        if (writing && (!(access & write_data) || requested == UINT64_MAX)) return eof;
        if (requested == current_position && synchronous) return offset;
        if (requested > INT64_MAX) return {};
        return requested;
    }
    static constexpr std::uint64_t current_position = UINT64_MAX - 1; // FILE_USE_FILE_POINTER_POSITION
};
struct IoTrace {
    Word site, ordinal, status, detail, information;
    std::string path;
    std::optional<std::uint64_t> file_offset;
};

constexpr Word align_up(Word value, Word alignment) { return (value + alignment - 1) & ~(alignment - 1); }

class OfflineBoot {
public:
    OfflineBoot(Xbe& image, Disc* disc, std::uint64_t budget, Word breakpoint, bool audio_output,
                std::filesystem::path capture, Word capture_index, InputScript input,
                PlayWindow* window = nullptr, Word frames = 0, std::filesystem::path storage = {},
                const DiagnosticOptions* diagnostics = nullptr, Word language = 1)
        : image_(image), disc_(disc), ram_(ram_end - guest_base), kernel_(0x10000), memory_(guest_base, ram_),
          arena_start_(align_up(image.image_end, 0x10000)), stack_bottom_(ram_end),
          audio_(memory_, platform_allocator(), audio_output),
          graphics_(memory_, platform_allocator(), std::move(capture), capture_index, window),
          window_(window), frame_limit_(frames), input_(std::move(input)), storage_(std::move(storage)), language_(language) {
        if (compiled_batch.empty() || !std::ranges::all_of(compiled_batch, [&](const auto& function) {
                return function.source_sha256 == image.sha256;
            })) {
            throw std::runtime_error("Compiled functions do not match the verified XBE");
        }
        image.load_preloaded(guest_base, ram_);
        if (window) {
            // 0x18EC2 enters the CPU spin only for frame intervals below this threshold.
            // 0x1880B also uses it to initialize the disabled limiter before reading the disc settings.
            // The elapsed-time calculation at 0x183C0 uses an independent hardware timer.
            memory_.store<Word>(0x0015E6FC, 0);
            services_.camera_extent = [](void* context, Word camera, unsigned field, Word value) {
                const auto& boot = *static_cast<OfflineBoot*>(context);
                if (field != 0x68 || !boot.window_->settings().widescreen()) return value;
                const auto scene = boot.memory_.load<Word>(0x01EED360);
                if (!scene || boot.memory_.load<Word>(camera + 0x14) != 1) return value;
                // RenderWare and both game-object frusta share the display projection.
                // The HUD camera and offscreen cameras keep their authored extents.
                for (const auto slot : {4U, 8U}) {
                    const auto object = boot.memory_.load<Word>(scene + slot);
                    if (object && boot.memory_.load<Word>(object + 0x30) == camera)
                        return std::bit_cast<Word>(std::bit_cast<float>(value) * aspect_widening(boot.window_->settings().aspect));
                }
                return value;
            };
            services_.name_widget = [](void* context, Word handle, Word name) {
                static_cast<OfflineBoot*>(context)->graphics_.name_widget(handle,name);
            };
            services_.draw_widget = [](void* context, Word widget) {
                static_cast<OfflineBoot*>(context)->graphics_.draw_widget(widget);
            };
            // Authored timer, rotation and hover increments, and smoothing factors.
            clock_.frame_step = [](void* context, Word authored) {
                return std::bit_cast<Word>(std::bit_cast<float>(authored) * static_cast<OfflineBoot*>(context)->original_frames());
            };
            clock_.frame_decay = [](void* context, Word authored) {
                return std::bit_cast<Word>(std::pow(std::bit_cast<float>(authored), static_cast<OfflineBoot*>(context)->original_frames()));
            };
            clock_.frame_due = [](void* context) {
                auto& boot = *static_cast<OfflineBoot*>(context);
                return boot.frame_cadence_.due(boot.memory_, boot.window_->settings().refresh_rate == 30);
            };
            audio_.output_gain(window->gain());
            recomp_options_ = std::make_unique<RecompOptions>(RecompOptions::Host{window->edit_settings(),
                [window] { window->settings_changed(); }, [window] { return window->renderer().max_samples(); }});
        }
        memory_.map(kernel_base, kernel_);
        set_page_access(guest_base,ram_end-guest_base,0);
        const auto end = align_up(image.image_end, page);
        set_page_access(end, ram_end - end, Memory::inaccessible);
        for (const auto& section : image.sections()) if (!(section.flags & 2)) set_section_access(section, false);
        memory_.guard_primary_pages(blocked_pages_);
        constexpr auto physical_offset = physical_first - guest_base;
        memory_.map(physical_base + physical_first, std::span(ram_).subspan(physical_offset), physical_offset);
        // The SDK returns this write-combined alias when the movie decoder locks a surface.
        memory_.map(write_combined_base + guest_base, ram_, 0);
        memory_.map_io(audio_register_page, page, nullptr,
            [](void*, Word offset, unsigned width) -> Word { throw DeviceStop{audio_register_page + offset, width, false}; },
            [](void*, Word offset, unsigned width, Word) { throw DeviceStop{audio_register_page + offset, width, true}; });
        diagnostic_.remaining = budget;
        diagnostic_.watch_address = game_main;
        diagnostic_.break_address = breakpoint;
        services_.context = this;
        services_.entries = dispatch_table(std::make_index_sequence<512>{});
        services_.platform = [](void* context, Cpu& cpu, Memory&, Word address) {
            auto& boot = *static_cast<OfflineBoot*>(context);
            if (address == 0x0002BCF0 && boot.window_)
                return boot.candle_timing_.update(cpu, boot.memory_, boot.window_->settings().refresh_rate == 30);
            const auto api = static_cast<PlatformApi>(address);
            boot.graphics_.advance_display(boot.interrupt_time());
            const auto handled = boot.input_api(api, cpu) || boot.graphics_.invoke(api, cpu);
            const auto ticks = boot.interrupt_time() / 100;
            if (boot.graphics_.captured()) boot.audio_.mark_capture(ticks);
            return handled || boot.audio_.invoke(api, cpu, ticks);
        };
        services_.resolve_module = [](void* context, Cpu& cpu, Word caller) {
            return static_cast<OfflineBoot*>(context)->resolve_module(cpu, caller);
        };
        directories_.emplace(disk);
        scratch_files_.emplace(std::string(disk_prefix) + '0', std::vector<std::byte>(0xA00));
        for (unsigned i = 0; i < cache_partitions; ++i) {
            scratch_files_.try_emplace(std::string(disk_prefix) + char('3' + i));
        }
        if (!storage_.empty()) open_storage();
        initialize_exports();
        if (window && disc) audio_.prepare_disc_effects(*disc);
        if (window && diagnostics) {
            diagnostics_ = std::make_unique<PlayDiagnostics>(*diagnostics, *window,
                [this](const std::filesystem::path& dir) { capture_state(dir); },
                [this](FrameCounters& counters) {
                    counters.checkpoints = checkpoints();
                    counters.scheduler_idle_ticks = scheduler_idle_ticks_;
                    counters.audio_frames = audio_.frames();
                    // The loop at 0x00018D25 increments this counter at 0x00018EC9.
                    constexpr Word engine_slot = 0x01EED350, updates_offset = 0x298;
                    const auto engine = memory_.load<Word>(engine_slot);
                    if (engine >= guest_base && engine <= ram_end - updates_offset - sizeof(Word)) {
                        counters.engine = engine;
                        counters.engine_seconds = std::bit_cast<float>(memory_.load<Word>(engine + 0x27C));
                        std::memcpy(&counters.engine_updates, ram_.data() + (engine - guest_base) + updates_offset,
                                    sizeof(counters.engine_updates));
                    }
                });
            graphics_.diagnostics(diagnostics_.get());
        }
    }

    int run(std::ostream& output = std::cout) {
        CompiledRam::Scope ram_scope(compiled_ram_);
        const bool converted = !host::thread_is_fiber();
        scheduler_ = converted ? host::convert_thread_to_fiber() : host::current_fiber();
        if (!scheduler_) throw std::runtime_error("Cannot start the native guest scheduler");
        struct SchedulerScope {
            OfflineBoot& boot;
            bool converted;
            ~SchedulerScope() {
                boot.stop_threads();
                if (converted) host::convert_fiber_to_thread();
            }
        } scheduler_scope{*this, converted};
        if (window_) {
            epoch_ = host::file_time_now();
            window_->begin();
        }
        auto& boot_thread = create(image_.entry, 0, 0, image_.stack_commit, 0, false);
        last_cpu_ = &boot_thread.cpu;
        std::string status = "returned", reason;
        try {
            schedule();
            if (quit_) status = "closed";
            else if (frame_limit_ && graphics_.scanouts() >= frame_limit_) status = "frame_limit";
        } catch (const KernelStop& stop) {
            failure_ordinal_ = stop.ordinal;
            stop_address_ = stop.address;
            reason = stop.reason;
            status = "kernel_boundary";
        } catch (const NativeBoundary& stop) {
            stop_address_ = stop.address;
            reason = stop.what();
            const std::string_view message = stop.what();
            status = message.ends_with("execution diagnostic budget exhausted") ? "budget" :
                     message.ends_with("execution diagnostic breakpoint reached") ? "breakpoint" : "native_boundary";
        } catch (const DeviceStop& stop) {
            device_stop_ = stop;
            status = "device_boundary";
            reason = "Xbox audio processing unit register access requires a device backend";
        } catch (const std::exception& stop) {
            reason = stop.what();
            status = "guest_error";
        }
        try {
            // Saves that an earlier commit could not write are still due after a stop.
            if ((reason.empty() || !storage_error_.empty()) && !storage_writes_open()) commit_storage();
            if (!storage_error_.empty()) throw std::runtime_error(storage_error_);
        } catch (const std::exception& stop) {
            if (reason.empty() || status == "breakpoint") status = "guest_error";
            if (!reason.empty()) reason += ". ";
            reason += stop.what();
        }
        const bool unfinished = diagnostics_ && !diagnostics_->finish();
        if (unfinished) {
            if (!reason.empty()) reason += ". ";
            reason += "A requested diagnostic capture did not complete";
        }
        if (graphics_.capture_pending()) {
            if (!reason.empty()) reason += ". ";
            reason += "The requested frame was never captured";
        }
        const bool success = status == "returned" || status == "breakpoint" || status == "closed" || status == "frame_limit";
        const bool missing_capture = unfinished || graphics_.capture_pending();
        if (success && missing_capture) status = "capture_failed";
        report(output, status, reason, boot_thread);
        if (missing_capture) return 3;
        return success ? 0 : status == "budget" ? 4 : 3;
    }

    std::vector<VertexProgram> material_programs() {
        // XAPI startup initializes the CRT heap before calling game main. The
        // offline builder needs the heap and SDK assembler, but no disc or GPU.
        std::ostringstream startup;
        if (run(startup) || stop_address_ != game_main)
            throw std::runtime_error("Could not initialize the shader assembler: " + startup.str());
        auto cpu = threads_.front().cpu;
        cpu.preempt = nullptr;
        cpu.diagnostic = nullptr;
        const Word stack = (cpu.registers[esp] - 128) & ~15U;
        const auto call = [&](Word target, Word argument) {
            cpu.registers[esp] = stack;
            memory_.store(stack, return_address);
            memory_.store(stack + 4, argument);
            invoke_native(cpu, memory_, target);
            if (cpu.eip != return_address || cpu.registers[esp] != stack + 4)
                throw NativeBoundary(target, "Unexpected shader builder return");
            return cpu.registers[eax];
        };
        // Default RenderWare allocation and formatting callbacks installed by
        // 0xA869B and 0xB1F20. All three targets are in the verified executable.
        memory_.store<Word>(0x01F4E790, 0x000BD62E);
        memory_.store<Word>(0x01F4E794, 0x000BD72D);
        memory_.store<Word>(0x01F4E750, 0x000BAC05);
        std::vector<VertexProgram> programs;
        // The SDK selects these three built-in transforms at 0x118771–0x11878F.
        for (const auto [address, slots] : {std::pair{0x00121A00U,12U}, {0x00121AC0U,11U}, {0x00121B70U,12U}}) {
            VertexProgram program;
            std::memcpy(program.tokens.data(), memory_.read_access(address, slots * 16), slots * 16);
            programs.push_back(normalize_vertex_program(program));
        }
        // 0xB8689 stores the skin weight count. The draw at 0xB912A supplies
        // the two light counts and the high material flag. Bake common lighting
        // combinations; the general bytecode handles other uploads.
        for (Word weights = 1; weights <= 4; ++weights) {
            for (Word directional = 0; directional <= 1; ++directional) {
                for (Word point = 0; point <= 3; ++point) {
                    for (Word material_flag : {0U, 0x80000000U}) {
                        const Word key = weights | (directional << 8) | (point << 16) | material_flag;
                        memory_.store(stack + 16, key);
                        const Word address = call(0x000B7720, stack + 16);
                        VertexProgram program;
                        const auto count = memory_.load<std::uint16_t>(address + 2);
                        if (!count || count > program.tokens.size())
                            throw NativeBoundary(address, "Invalid assembled material " + hex32(key));
                        std::memcpy(program.tokens.data(), memory_.read_access(address + 4, count * 16), count * 16);
                        if (!(program.tokens[count-1][3] & 1))
                            throw NativeBoundary(address, "Unterminated material program " + hex32(key));
                        programs.push_back(normalize_vertex_program(program));
                        call(0x000BD72D, address);
                    }
                }
            }
        }
        std::ranges::sort(programs);
        programs.erase(std::unique(programs.begin(), programs.end()), programs.end());
        return programs;
    }

private:
    Xbe& image_;
    Disc* disc_;
    std::vector<std::byte> ram_, kernel_;
    Memory memory_;
    CompiledRam compiled_ram_{memory_};
    Word arena_start_, stack_bottom_;
    std::map<Word, Word> allocations_;
    std::set<Word> virtual_allocations_;
    std::array<std::uint8_t, (ram_end - guest_base) / page> blocked_pages_{};
    std::deque<Thread> threads_;
    std::uint64_t completed_quanta_ = 0;
    std::map<Word,Word> free_stacks_;
    Word next_thread_id_ = 4;
    std::map<Word, Thread*> handles_;
    std::map<Word, std::shared_ptr<Event>> events_;
    std::map<Word, std::string> link_handles_;
    std::map<Word, OpenFile> files_;
    std::set<std::string> directories_;
    std::map<std::string, std::vector<std::byte>> scratch_files_;
    std::map<std::string, Word> file_reservations_;
    std::map<std::string, FileTimes> file_times_;
    std::set<std::string> pending_deletions_;
    std::map<std::string, std::string> links_;
    std::map<Word, Timer> timers_;
    std::deque<Word> dpcs_;
    std::vector<ModuleInstance> modules_;
    std::vector<Word> shutdown_registrations_;
    KernelServices services_;
    CandleTiming candle_timing_;
    FrameCadence frame_cadence_;
    GuestClock clock_{this, [](void* context) -> std::uint64_t {
        auto& boot = *static_cast<OfflineBoot*>(context);
        const auto now = boot.interrupt_time();
        return now / 10000000 * 733333333ULL + now % 10000000 * 733333333ULL / 10000000;
    }};
    ExecutionDiagnostic diagnostic_;
    Thread* current_ = nullptr;
    Cpu* last_cpu_ = nullptr;
    Cpu callback_cpu_;
    void* scheduler_ = nullptr;
    std::exception_ptr thread_failure_;
    std::size_t next_thread_{};
    bool stopping_{};
    std::array<std::uint64_t, 512> service_calls_{};
    std::optional<unsigned> failure_ordinal_;
    std::optional<Word> stop_address_;
    std::optional<DeviceStop> device_stop_;
    std::string last_io_path_;
    std::set<std::string, std::less<>> skipped_movies_;
    std::deque<IoTrace> io_;
    Word last_service_site_ = 0, last_service_return_ = 0, next_handle_ = 4;
    GuestAudio audio_;
    GuestGraphics graphics_;
    std::unique_ptr<PlayDiagnostics> diagnostics_;
    PlayWindow* window_;
    std::unique_ptr<RecompOptions> recomp_options_;
    Word frame_limit_;
    bool quit_{};
    InputScript input_;
    std::set<Word> input_handles_;
    Word input_packet_{}, start_presses_{}, confirm_presses_{}, b_presses_{};
    GamepadState last_input_;
    Word flicker_filter_{};
    bool luma_filter_{};
    std::uint64_t idle_time_{};
    std::uint64_t scheduler_idle_ticks_{};
    std::uint64_t epoch_ = 133801632000000000ULL;
    std::filesystem::path storage_;
    Word language_;
    host::LockFile storage_lock_;
    std::array<std::byte,16> storage_key_{};
    Word storage_volume_serial_{};
    bool storage_dirty_{};
    std::string storage_error_; // Set while saves in memory still wait for a commit.
    std::uint64_t storage_retry_{}, storage_notice_{};
    Word storage_failures_{};

    // The original 30 Hz frames in one engine update. 0x1855F stores its elapsed seconds.
    float original_frames() const {
        const auto engine = memory_.load<Word>(0x01EED350);
        if (!engine || window_->settings().refresh_rate == 30) return 1;
        return 30.f * std::bit_cast<float>(memory_.load<Word>(engine + 0x290));
    }
    GuestAllocator platform_allocator() {
        return {this, [](void* context, Word size) {
            auto& boot = *static_cast<OfflineBoot*>(context);
            return size && size <= ram_end ? boot.reserve(0, align_up(size, page)) : 0;
        }, [](void* context, Word address) {
            static_cast<OfflineBoot*>(context)->release_allocation(address);
        }};
    }

    std::uint64_t interrupt_time() const { return window_ ? window_->time() : idle_time_ + diagnostic_.visits * 100; }
    std::uint64_t checkpoints() const {
        auto count = diagnostic_.visits + completed_quanta_;
        for (const auto& thread : threads_)
            if (!thread.cpu.diagnostic && thread.stack_bytes) count += 1024 - thread.cpu.quantum_remaining;
        return count;
    }
    std::uint64_t system_time() const { return epoch_ + interrupt_time(); }

    template<std::size_t Ordinal>
    static void dispatch(void* context, Cpu& cpu, Memory&) {
        auto& boot = *static_cast<OfflineBoot*>(context);
        ++boot.service_calls_[Ordinal];
        boot.last_service_site_ = cpu.eip;
        boot.last_service_return_ = boot.memory_.load<Word>(cpu.registers[esp]);
        boot.update_clock();
        boot.service(Ordinal, cpu);
    }

    template<std::size_t... Ordinal>
    static auto dispatch_table(std::index_sequence<Ordinal...>) -> decltype(KernelServices::entries) {
        return {dispatch<Ordinal>...};
    }

    void initialize_exports() {
        // The CRT probes a PE header at the Xbox kernel base. This module only exports native data.
        memory_.store<std::uint16_t>(kernel_base, 0x5A4D);
        memory_.store<Word>(kernel_base + 0x3C, 0x100);
        memory_.store<Word>(kernel_base + 0x100, 0x4550);
        memory_.store<std::uint16_t>(kernel_base + 0x104, 0x14C);
        memory_.store<std::uint16_t>(kernel_base + 0x106, 1);
        memory_.store<std::uint16_t>(kernel_base + 0x114, 0xE0);
        memory_.store<std::uint16_t>(kernel_base + 0x118, 0x10B);
        memory_.store<Word>(kernel_base + 0x134, kernel_base);
        memory_.store<Word>(kernel_base + 0x138, page);
        memory_.store<Word>(kernel_base + 0x150, static_cast<Word>(kernel_.size()));
        std::memcpy(memory_.access(kernel_base + 0x1F8, 5), ".data", 5);
        memory_.store<std::uint64_t>(gdt + 8, 0x00CF9B000000FFFF);
        memory_.store<std::uint64_t>(gdt + 16, 0x00CF93000000FFFF);
        memory_.store<Word>(shutdown_list, shutdown_list);
        memory_.store<Word>(shutdown_list + 4, shutdown_list);
        for (const auto& import : image_.imports()) {
            const Word address = kernel_data_export(import.ordinal) ? kernel_data_address(import.ordinal) :
                                                                     kernel_call_address(import.ordinal);
            memory_.store(import.address, address);
            if (import.ordinal == 323) {
                std::memcpy(memory_.access(address,storage_key_.size()),storage_key_.data(),storage_key_.size());
            } else if (import.ordinal == 324) {
                memory_.store<std::uint16_t>(address, 1);
                memory_.store<std::uint16_t>(address + 4, 5838);
            } else if (import.ordinal == 326) {
                constexpr char name[] = "\\Device\\CdRom0\\default.xbe";
                memory_.store<std::uint16_t>(address, sizeof(name) - 1);
                memory_.store<std::uint16_t>(address + 2, sizeof(name));
                memory_.store<Word>(address + 4, address + 8);
                std::memcpy(memory_.access(address + 8, sizeof(name)), name, sizeof(name));
            } else if (import.ordinal == 357) {
                // The idle IDE queue's DeviceListHead points to itself (0x000C631C).
                const Word head = address + 0x28;
                memory_.store(head, head);
                memory_.store(head + 4, head);
            } else if (import.ordinal == 356) memory_.store<Word>(address, 6);
            else if (import.ordinal == 40) memory_.store(address, cache_partitions);
        }
    }

    Word argument(const Cpu& cpu, unsigned index) const {
        return memory_.load<Word>(cpu.registers[esp] + 4 + 4 * index);
    }

    void finish(Cpu& cpu, unsigned arguments, std::optional<Word> result = {}) {
        cpu.eip = memory_.load<Word>(cpu.registers[esp]);
        cpu.registers[esp] += 4 * (1 + arguments);
        if (result) cpu.registers[eax] = *result;
    }

    Thread& create(Word routine, Word context, Word system, Word stack_size, Word tls, bool suspended) {
        auto slot = std::ranges::find_if(threads_, [](const Thread& t){return t.exited && !t.stack_bytes;});
        if ((slot == threads_.end() && threads_.size() >= 64) || stack_size > ram_end - arena_start_ || tls >= ram_end - arena_start_) {
            throw std::runtime_error("Offline guest thread memory limit");
        }
        const auto size = align_up(stack_size ? stack_size : image_.stack_commit, page);
        if (size < 32 || tls > size - 32) throw std::runtime_error("Invalid guest stack or TLS size");
        const auto needed = size + page;
        const auto hole = std::ranges::find_if(free_stacks_,[&](const auto& h){return h.second >= needed;});
        Word base;
        if (hole != free_stacks_.end()) {
            base = hole->first;
            auto remaining = hole->second - needed;
            free_stacks_.erase(hole);
            if (remaining) free_stacks_.emplace(base + needed,remaining);
        } else {
            if (needed > stack_bottom_ - arena_start_ || (!allocations_.empty() &&
                allocations_.rbegin()->first + allocations_.rbegin()->second > stack_bottom_ - needed))
                throw std::runtime_error("Insufficient guest stack memory");
            base = stack_bottom_ -= needed;
        }
        set_page_access(base, needed, 0);
        std::memset(memory_.access(base,needed),0,needed);
        const auto stack_top = base + needed;
        const auto object = base | 0x80000000U;
        const auto tib = object + 0x400;
        Thread& thread = slot == threads_.end() ? threads_.emplace_back() : *slot;
        thread = Thread{};
        thread.stack_bytes = needed;
        thread.boot = this;
        thread.id = next_thread_id_;
        next_thread_id_ += 4;
        thread.routine = routine;
        thread.system = system;
        thread.suspended = suspended;
        thread.object = object;
        memory_.store<std::uint8_t>(object, 6);
        memory_.store<Word>(object + 0x1C, stack_top);
        memory_.store<Word>(object + 0x20, base + page);
        memory_.store<Word>(object + 0x28, tls ? stack_top - tls : 0);
        memory_.store<Word>(object + 0x12C, thread.id);
        memory_.store<Word>(tib, UINT32_MAX);
        memory_.store<Word>(tib + 4, stack_top);
        memory_.store<Word>(tib + 8, base + page);
        memory_.store<Word>(tib + 0x18, tib);
        memory_.store<Word>(tib + 0x1C, tib);
        memory_.store<Word>(tib + 0x20, tib + 0x28);
        memory_.store<Word>(tib + 0x28, object);
        auto& cpu = thread.cpu;
        cpu.kernel = &services_;
        cpu.clock = &clock_;
        cpu.diagnostic = &diagnostic_;
        cpu.preempt = [](Cpu& cpu) {
            auto& boot = *static_cast<OfflineBoot*>(cpu.kernel->context);
            if (!cpu.diagnostic) boot.completed_quanta_ += 1024;
            if (boot.window_ && boot.diagnostic_.reached_watch) cpu.diagnostic = nullptr;
            if ((cpu.flags & 0x200) && boot.memory_.load<std::uint8_t>(cpu.fs_base + 0x24) <= 1) {
                HostFloatingScope host(cpu.floating);
                boot.yield(cpu);
            }
        };
        cpu.fs_base = tib;
        cpu.fs_selector = 0x30;
        cpu.cs_selector = 8;
        cpu.ds_selector = cpu.ss_selector = 16;
        cpu.gdt_base = gdt;
        cpu.gdt_limit = 63;
        auto& sp = cpu.registers[esp];
        sp = (stack_top - tls - 16) & ~15U;
        memory_.store(sp, return_address);
        memory_.store(sp + 4, system ? routine : context);
        if (system) memory_.store(sp + 8, context);
        thread.fiber = host::create_fiber(8 * 1024 * 1024, fiber_entry, &thread);
        if (!thread.fiber) {
            thread.exited = true;
            retire_thread(thread);
            throw std::runtime_error("Cannot allocate a guest thread fiber");
        }
        return thread;
    }

    static void fiber_entry(void* parameter) {
        auto& thread = *static_cast<Thread*>(parameter);
        thread.boot->run_thread(thread);
        host::switch_to_fiber(thread.boot->scheduler_);
        std::terminate();
    }

    void run_thread(Thread& thread) {
        thread.started = true;
        try {
            invoke_native(thread.cpu, memory_, thread.system ? thread.system : thread.routine);
            if (thread.cpu.eip != return_address) throw NativeBoundary(thread.cpu.eip, "Unexpected thread return");
            thread.exit_status = thread.cpu.registers[eax];
            thread.returned = true;
        } catch (const ThreadExit& exit) {
            thread.exit_status = exit.status;
        } catch (...) {
            thread_failure_ = std::current_exception();
        }
        thread.exited = true;
        memory_.store<Word>(thread.object + 4, 1);
    }

    void yield(Cpu& cpu) {
        if (memory_.load<std::uint8_t>(cpu.fs_base + 0x24) > 1)
            throw NativeBoundary(cpu.eip, "Guest DPC attempted a blocking wait");
        host::switch_to_fiber(scheduler_);
        if (stopping_) throw ThreadExit{0xC0000120};
    }

    void schedule();
    void retire_thread(Thread& thread) {
        if (!thread.exited) return;
        if (thread.fiber) host::delete_fiber(std::exchange(thread.fiber,nullptr));
        if (&thread == &threads_.front() || !thread.stack_bytes || thread.waiters ||
            std::ranges::any_of(handles_,[&](const auto& h){return h.second == &thread;})) return;
        auto base = thread.object & 0x7FFFFFFFU;
        auto bytes = std::exchange(thread.stack_bytes,0U);
        if (!thread.cpu.diagnostic) completed_quanta_ += 1024 - thread.cpu.quantum_remaining;
        set_page_access(base, bytes, Memory::inaccessible);
        auto after = free_stacks_.lower_bound(base);
        if (after != free_stacks_.end() && base + bytes == after->first) {
            bytes += after->second;
            after = free_stacks_.erase(after);
        }
        if (after != free_stacks_.begin()) {
            auto before = std::prev(after);
            if (before->first + before->second == base) {
                base = before->first;
                bytes += before->second;
                free_stacks_.erase(before);
            }
        }
        if (base == stack_bottom_) stack_bottom_ += bytes;
        else free_stacks_.emplace(base,bytes);
    }
    void capture_state(const std::filesystem::path&) const;
    void stop_threads() {
        stopping_ = true;
        for (auto& thread : threads_) {
            if (!thread.fiber) continue;
            if (thread.started && !thread.exited) {
                current_ = &thread;
                host::switch_to_fiber(thread.fiber);
            }
            host::delete_fiber(thread.fiber);
        }
    }

    Word reserve(Word requested, Word size, Word alignment = page, Word first = 0, Word last = UINT32_MAX) {
        Word base = requested ? requested : align_up(std::max(arena_start_, first), alignment);
        if (base < arena_start_ || base >= stack_bottom_ || size > stack_bottom_ - base) return 0;
        for (const auto& [start, length] : allocations_) {
            if (start >= base && size <= start - base) break;
            if (start + length <= base) continue;
            if (requested) return 0;
            base = align_up(start + length, alignment);
        }
        if (base >= stack_bottom_ || size > stack_bottom_ - base || base > last || size - 1 > last - base) return 0;
        allocations_.emplace(base, size);
        set_page_access(base, size, 0);
        std::memset(memory_.access(base, size), 0, size);
        return base;
    }

    bool release_allocation(Word base) {
        const auto found = allocations_.find(base);
        if (found == allocations_.end() || virtual_allocations_.contains(base)) return false;
        set_page_access(base, found->second, Memory::inaccessible);
        allocations_.erase(found);
        return true;
    }

    void set_page_access(Word base, Word size, std::uint8_t restrictions) {
        const auto offset = base - guest_base;
        std::fill_n(blocked_pages_.begin() + offset / page, size / page, restrictions);
        const auto bytes = std::span(ram_).subspan(offset, size);
        compiled_ram_.map(base, bytes, !restrictions);
        compiled_ram_.map(write_combined_base + base, bytes, !restrictions);
        // The kernel occupies the first part of the physical mapping.
        const auto first = std::max(base, physical_first);
        if (first < base + size) compiled_ram_.map(physical_base + first, bytes.subspan(first - base), !restrictions);
    }

    void set_section_access(const Section& section, bool resident) {
        const auto end = section.address + section.size;
        auto first = section.address & ~(page - 1), last = align_up(end, page);
        if (!resident) {
            // A neighbor sharing the first or last page still owns its contents.
            if (section.head_reference && memory_.load<std::uint16_t>(section.head_reference)) first = align_up(section.address, page);
            if (section.tail_reference && memory_.load<std::uint16_t>(section.tail_reference)) last = end & ~(page - 1);
            if (last <= first) return;
            std::memset(ram_.data() + (first - guest_base), 0, last - first);
        }
        set_page_access(first, last - first, resident ? 0 : Memory::inaccessible);
    }

    std::string counted(Word address) const {
        const auto size = memory_.load<std::uint16_t>(address);
        if (!size) return {};
        if (size > memory_.load<std::uint16_t>(address + 2)) throw std::runtime_error("Invalid counted string");
        const auto buffer = memory_.load<Word>(address + 4);
        return {static_cast<const char*>(memory_.read_access(buffer, size)), size};
    }

    static std::string fold(std::string text) {
        for (auto& ch : text) if (ch >= 'a' && ch <= 'z') ch -= 'a' - 'A';
        return text;
    }

    Word new_handle() { return std::exchange(next_handle_, next_handle_ + 4); }
    std::string object_name(Word attributes, bool resolve = true) const;
    Word open_file(Cpu& cpu, bool create);
    Word set_file_disposition(const OpenFile& file, bool remove);
    void io_status(Word address, Word status, Word information = 0) {
        memory_.store(address, status);
        memory_.store(address + 4, information);
    }
    void trace_io(const Cpu& cpu, Word ordinal, Word status, Word detail, Word information,
                  std::optional<std::uint64_t> file_offset = {}) {
        if (window_ && !(diagnostics_ && (diagnostics_->measuring() || diagnostics_->capturing()))) return;
        if (io_.size() == 64) io_.pop_front();
        io_.push_back({cpu.eip, ordinal, status, detail, information, last_io_path_, file_offset});
    }
    void service(unsigned ordinal, Cpu& cpu);
    bool input_api(PlatformApi api, Cpu& cpu);
    NativeFunction resolve_module(Cpu& cpu, Word caller);
    std::uint64_t due_time(std::uint64_t raw) const {
        const auto now = interrupt_time();
        if (raw >> 63) return now + (0 - raw);
        return raw > epoch_ + now ? raw - epoch_ : now;
    }
    template<class Signaled>
    Word wait(Cpu& cpu, Word timeout, Signaled signaled, std::uint64_t next_signal = UINT64_MAX) {
        const auto deadline = timeout ? due_time(memory_.load<std::uint64_t>(timeout)) : UINT64_MAX;
        while (!signaled()) {
            if (interrupt_time() >= deadline) return wait_timeout;
            current_->wake = signaled;
            current_->deadline = std::min(deadline, next_signal);
            yield(cpu);
            current_->wake = {};
            current_->deadline = UINT64_MAX;
        }
        return 0;
    }
    bool queue_dpc(Word address, Word argument1, Word argument2);
    void dispatch_dpcs(Thread& thread);
    void update_clock() {
        graphics_.advance_display(interrupt_time());
        memory_.store<Word>(kernel_data_address(156), static_cast<Word>(interrupt_time() / 10000));
        for (auto it = timers_.begin(); it != timers_.end();) {
            if (it->second.due > interrupt_time()) {
                ++it;
                continue;
            }
            if (it->second.dpc) queue_dpc(it->second.dpc, 0, 0);
            memory_.store<std::uint8_t>(it->first + 3, 0);
            memory_.store<Word>(it->first + 4, 1);
            it = timers_.erase(it);
        }
    }
    void report(std::ostream&, std::string_view status, std::string_view reason, const Thread& boot_thread) const;
    void open_storage();
    void flush_storage();
    bool commit_storage();
    bool storage_writes_open() const {
        return std::ranges::any_of(files_, [](const auto& entry) {
            return entry.second.modified && persistent_path(entry.second.path);
        });
    }
    Word allocated_size(const std::string& path, Word size) const {
        const auto found = file_reservations_.find(path);
        return std::max(align_up(size, disk_cluster), found == file_reservations_.end() ? 0U : found->second);
    }
    std::uint64_t data_volume_used(std::string_view new_path = {}, bool new_directory = false) const {
        std::uint64_t used = new_directory ? disk_cluster : 0, metadata = save_magic.size() + 4;
        std::size_t entries = 0;
        const auto account_header = [&](std::string_view path) {
            if (persistent_path(path)) {
                ++entries;
                metadata += 8 + sizeof(FileTimes) + path.size();
            }
        };
        account_header(new_path);
        for (const auto& path : directories_) {
            used += disk_cluster;
            account_header(path);
        }
        for (const auto& [path, bytes] : scratch_files_) {
            if (!path.starts_with(disk) || path.size() <= disk.size() || path[disk.size()] != '\\') continue;
            used += allocated_size(path, static_cast<Word>(bytes.size()));
            account_header(path);
        }
        if (!new_path.empty() && persistent_path(new_path) &&
            (entries > archive_entries || new_path.size() > archive_path_limit)) return cache_capacity + 1ULL;
        return used + ((metadata + disk_cluster - 1) / disk_cluster) * disk_cluster;
    }
    std::uint64_t data_volume_free() const {
        return cache_capacity - std::min<std::uint64_t>(data_volume_used(), cache_capacity);
    }
    bool can_allocate(const std::string& path, Word bytes) const {
        const auto previous = allocated_size(path, static_cast<Word>(scratch_files_.at(path).size()));
        const auto next = align_up(bytes, disk_cluster);
        return next <= previous || next - previous <= data_volume_free();
    }
    FileTimes file_times(const std::string& path) const {
        const auto found = file_times_.find(path);
        return found == file_times_.end() ? FileTimes{} : found->second;
    }
    void file_written(OpenFile& file) {
        auto& times = file_times_[file.path];
        times.written = times.changed = system_time();
        file.modified = true;
        storage_changed(file.path);
    }
    void storage_changed(std::string_view path) { storage_dirty_ |= !storage_.empty() && persistent_path(path); }
};

void OfflineBoot::open_storage() {
    storage_ = std::filesystem::absolute(storage_).lexically_normal();
    std::filesystem::create_directories(storage_);
    if (!storage_lock_.open(storage_ / "playtest.lock")) throw std::runtime_error("Cannot lock playtest storage: " + path_text(storage_));
    const auto path = storage_ / "saves.bin";
    const auto key = storage_ / "storage.key";
    if (!std::filesystem::exists(key)) {
        if (std::filesystem::exists(path)) throw std::runtime_error("The playtest save archive requires its original storage.key");
        try { host::random_bytes(storage_key_.data(), storage_key_.size()); }
        catch (const std::exception&) { throw std::runtime_error("Cannot create the playtest save identity"); }
        const auto pending = storage_ / std::format("storage-{}.tmp", host::process_id());
        write_text(pending,{reinterpret_cast<const char*>(storage_key_.data()),storage_key_.size()});
        try { host::replace_file(pending, key); }
        catch (const std::system_error&) {
            std::error_code error;
            std::filesystem::remove(pending,error);
            throw std::runtime_error("Cannot create the playtest save identity");
        }
    } else {
        File identity(key);
        if (identity.size() != storage_key_.size()) throw std::runtime_error("Invalid storage.key in the playtest directory");
        identity.read(0,storage_key_);
    }
    Sha1 identity_hash;
    identity_hash.reset();
    identity_hash.update(storage_key_);
    storage_volume_serial_ = u32(identity_hash.finish(), 0);
    for (const auto folder : {"UDATA", "TDATA"}) {
        const auto parent = std::string(disk) + '\\' + folder;
        directories_.insert(parent);
        directories_.insert(parent + "\\5451000E"); // Title ID from the verified XBE certificate.
    }
    if (!std::filesystem::exists(path)) return;
    File file(path);
    if (file.size() < save_magic.size() + 4 || file.size() > cache_capacity) throw std::runtime_error("Invalid playtest save archive size");
    const auto header = file.read(0, save_magic.size() + 4);
    const std::string_view magic(reinterpret_cast<const char*>(header.data()), save_magic.size());
    const bool legacy = magic == legacy_save_magic;
    if (!legacy && magic != save_magic)
        throw std::runtime_error("Unknown playtest save archive format");
    FileTimes legacy_times;
    if (legacy) {
        std::uint64_t timestamp;
        try { timestamp = host::file_write_time(path); }
        catch (const std::exception&) { throw std::runtime_error("Cannot read playtest save archive timestamps"); }
        legacy_times = {timestamp, timestamp, timestamp, timestamp};
    }
    const auto count = u32(header, save_magic.size());
    if (count > archive_entries) throw std::runtime_error("Playtest save archive contains too many entries");
    std::set<std::string> seen;
    std::uint64_t offset = header.size();
    for (Word i=0;i<count;++i) {
        const auto entry = file.read(offset,8);
        const auto length = u32(entry,0), size = u32(entry,4);
        offset += entry.size();
        if (!length || length > archive_path_limit || (size != UINT32_MAX && size > file_limit)) throw std::runtime_error("Invalid playtest save entry");
        auto times = legacy_times;
        if (!legacy) {
            file.read(offset, std::as_writable_bytes(std::span(&times, 1)));
            offset += sizeof(times);
        }
        const auto bytes = file.read(offset,length);
        std::string name(reinterpret_cast<const char*>(bytes.data()),bytes.size());
        offset += length;
        if (!persistent_path(name) || name.find('\0') != std::string::npos || !seen.insert(name).second)
            throw std::runtime_error("Invalid or duplicate playtest save path");
        file_times_.insert_or_assign(name, times);
        if (size == UINT32_MAX) directories_.insert(std::move(name));
        else {
            scratch_files_.insert_or_assign(std::move(name), file.read(offset,size));
            offset += size;
        }
    }
    if (offset != file.size()) throw std::runtime_error("Unexpected bytes in playtest save archive");
}

void OfflineBoot::flush_storage() {
    if (!storage_dirty_) return;
    const auto count = std::ranges::count_if(directories_,persistent_path) +
        std::ranges::count_if(scratch_files_,[](const auto& entry) { return persistent_path(entry.first); });
    if (count > archive_entries) throw std::runtime_error("Playtest saves exceed the entry limit");
    // A program that held the last pending file can have kept it from being removed.
    const auto pending = storage_ / std::format("saves-{}-{}.tmp", host::process_id(), storage_failures_);
    std::ofstream out(pending,std::ios::binary | std::ios::noreplace);
    if (!out) throw std::runtime_error("Cannot create a playtest save archive");
    const auto word = [&](Word value) { out.write(reinterpret_cast<const char*>(&value),sizeof(value)); };
    const auto entry = [&](const std::string& path, Word size) {
        if (path.size() > archive_path_limit) throw std::runtime_error("Playtest save path exceeds its limit");
        word(static_cast<Word>(path.size()));
        word(size);
        const auto times = file_times(path);
        out.write(reinterpret_cast<const char*>(&times), sizeof(times));
        out.write(path.data(),static_cast<std::streamsize>(path.size()));
    };
    try {
        out.write(save_magic.data(),save_magic.size());
        word(static_cast<Word>(count));
        for (const auto& path : directories_) if (persistent_path(path)) entry(path,UINT32_MAX);
        for (const auto& [path,data] : scratch_files_) if (persistent_path(path)) {
            entry(path,static_cast<Word>(data.size()));
            if (!data.empty()) out.write(reinterpret_cast<const char*>(data.data()),static_cast<std::streamsize>(data.size()));
        }
        const auto size = out.tellp();
        out.close();
        bool committed = out && size >= 0 && size <= cache_capacity;
        if (committed) {
            try { host::replace_file(pending, storage_ / "saves.bin"); }
            catch (const std::system_error&) { committed = false; }
        }
        if (!committed) throw std::runtime_error("Cannot commit playtest saves: " + path_text(storage_));
    } catch (...) {
        if (out.is_open()) out.close();
        std::error_code error;
        std::filesystem::remove(pending,error);
        throw;
    }
    storage_dirty_ = false;
    if (storage_error_.empty()) return;
    storage_error_.clear();
    storage_notice_ = 0;
    if (window_) window_->notify(Notice::success, "Saves written");
}

// The saves stay in memory when the archive cannot be written, so the title
// goes on. The next close tries again, and so does the end of the session.
bool OfflineBoot::commit_storage() {
    constexpr std::uint64_t second = 10000000;
    try { flush_storage(); }
    catch (const std::exception& error) {
        storage_error_ = error.what();
        ++storage_failures_;
        const auto now = interrupt_time();
        storage_retry_ = now + 5 * second;
        if (window_ && now >= storage_notice_) {
            window_->notify(Notice::error, "Saves were not written", "The game will try again");
            storage_notice_ = now + 60 * second;
        }
        return false;
    }
    return true;
}

void OfflineBoot::schedule() {
    for (;;) {
        if (window_) {
            if (!window_->poll() || window_->restart_due(graphics_.scanouts())) {quit_ = true; return;}
            audio_.output_gain(window_->gain());
        }
        if (diagnostics_) diagnostics_->poll();
        if (frame_limit_ && graphics_.scanouts() >= frame_limit_) return;
        update_clock();
        if (!dpcs_.empty()) {
            const auto thread = std::ranges::find_if(threads_, [](const Thread& thread) {
                return thread.started && !thread.exited && !thread.suspended && (thread.cpu.flags & 0x200);
            });
            if (thread != threads_.end()) dispatch_dpcs(*thread);
        }
        Thread* selected = nullptr;
        bool unfinished = false;
        auto next_due = UINT64_MAX;
        const auto now = interrupt_time();
        for (std::size_t i = 0; i < threads_.size(); ++i) {
            const auto index = (next_thread_ + i) % threads_.size();
            auto& thread = threads_[index];
            if (thread.exited) continue;
            unfinished = true;
            if (thread.suspended) continue;
            if (thread.wake && thread.deadline > now && !thread.wake()) {
                next_due = std::min(next_due, thread.deadline);
                continue;
            }
            selected = &thread;
            next_thread_ = (index + 1) % threads_.size();
            break;
        }
        if (!unfinished) return;
        if (selected) {
            current_ = selected;
            last_cpu_ = &selected->cpu;
            host::switch_to_fiber(selected->fiber);
            if (selected->exited) retire_thread(*selected);
            if (thread_failure_) std::rethrow_exception(thread_failure_);
            continue;
        }
        for (const auto& [address, timer] : timers_) next_due = std::min(next_due, timer.due);
        if (next_due == UINT64_MAX)
            throw NativeBoundary(last_cpu_->eip, "All guest threads are waiting without a signal source");
        if (window_) {
            const auto start = window_->time();
            host::sleep_milliseconds(1);
            scheduler_idle_ticks_ += window_->time() - start;
        }
        else idle_time_ += next_due - now;
    }
}

bool OfflineBoot::queue_dpc(Word address, Word argument1, Word argument2) {
    if (memory_.load<std::uint8_t>(address + 2)) return false;
    if (dpcs_.size() >= 1024) throw std::runtime_error("Guest DPC queue is full");
    memory_.store(address + 20, argument1);
    memory_.store(address + 24, argument2);
    memory_.store<std::uint8_t>(address + 2, 1);
    dpcs_.push_back(address);
    return true;
}

void OfflineBoot::dispatch_dpcs(Thread& thread) {
    current_ = &thread;
    while (!dpcs_.empty()) {
        const auto address = dpcs_.front();
        dpcs_.pop_front();
        memory_.store<std::uint8_t>(address + 2, 0);
        callback_cpu_ = thread.cpu;
        auto& cpu = callback_cpu_;
        cpu.preempt = nullptr;
        cpu.floating.active = false;
        cpu.floating.host_context = nullptr;
        last_cpu_ = &cpu;
        const auto irql = cpu.fs_base + 0x24;
        const auto prior = memory_.load<std::uint8_t>(irql);
        const auto stack = cpu.registers[esp] - 64;
        cpu.registers[esp] = stack;
        memory_.store(stack, return_address);
        memory_.store(stack + 4, address);
        for (Word i = 0; i < 3; ++i) memory_.store(stack + 8 + i * 4, memory_.load<Word>(address + 16 + i * 4));
        memory_.store<std::uint8_t>(irql, 2);
        try {
            invoke_native(cpu, memory_, memory_.load<Word>(address + 12));
            if (cpu.eip != return_address || cpu.registers[esp] != stack + 20)
                throw NativeBoundary(cpu.eip, "Guest DPC returned with an unexpected stack");
        } catch (...) {
            memory_.store(irql, prior);
            throw;
        }
        memory_.store(irql, prior);
        last_cpu_ = &thread.cpu;
    }
}

bool OfflineBoot::input_api(PlatformApi api, Cpu& cpu) {
    const auto scripted = [](const auto& buttons) {
        return std::ranges::any_of(buttons, [](const auto& pulses) { return !pulses.empty(); });
    };
    const bool connected = window_ || !input_.start.empty() || scripted(input_.face) ||
        scripted(input_.dpad) || !input_.stick.empty();
    const auto arg = [&](unsigned i) { return argument(cpu, i); };
    const auto done = [&](unsigned count, std::optional<Word> result = {}) {
        finish(cpu, count, result);
        return true;
    };
    if (api == PlatformApi::InputInitialize) {
        const auto count = arg(0), descriptors = arg(1);
        if (count > 32 || (count && !descriptors))
            throw NativeBoundary(cpu.eip, "Invalid Xbox input preallocation table");
        for (Word i = 0; i < count; ++i) {
            const auto type = memory_.load<Word>(descriptors + 8 * i);
            memory_.fill_elements<Word>(type, 0, 3, false);
        }
        if (connected) {
            memory_.store<Word>(gamepad_type, 1);
            memory_.store<Word>(gamepad_type + 4, 1);
        }
        return done(2);
    }
    if (!connected) return false;
    if (api == PlatformApi::InputOpen) {
        if (arg(0) != gamepad_type || arg(1) || arg(2)) return done(4, 0);
        const auto parameters = arg(3);
        if (parameters && !(memory_.load<std::uint8_t>(parameters) & 1))
            throw NativeBoundary(cpu.eip, "Native controller requires automatic polling");
        const auto handle = new_handle();
        input_handles_.insert(handle);
        return done(4, handle);
    }
    if (api == PlatformApi::InputClose) {
        input_handles_.erase(arg(0));
        return done(1);
    }
    if (api == PlatformApi::InputFeedback) {
        const auto feedback = arg(1);
        const auto event = memory_.load<Word>(feedback + 4);
        const auto found = events_.find(event);
        Word status = !input_handles_.contains(arg(0)) ? 1167 : event && found == events_.end() ? 6 : 0;
        if (!status && window_) status = window_->rumble(memory_.load<std::uint16_t>(feedback + 66),
                                                         memory_.load<std::uint16_t>(feedback + 68));
        memory_.store(feedback, status);
        if (event && found != events_.end()) found->second->signaled = true;
        return done(2, status);
    }
    if (api != PlatformApi::InputState) return false;
    if (!input_handles_.contains(arg(0))) return done(2, 1167); // ERROR_DEVICE_NOT_CONNECTED
    const auto scanout = graphics_.scanouts();
    const auto pulse = [&](const auto& inputs) {
        return std::ranges::any_of(inputs, [&](Word first) { return scanout >= first && scanout - first < 4; });
    };
    auto state = window_ ? window_->input() : GamepadState{};
    if (pulse(input_.start)) state.buttons |= 0x10;
    for (unsigned button = 0; button < input_.face.size(); ++button) {
        if (pulse(input_.face[button])) state.pressure[button] = 255;
    }
    for (unsigned direction = 0; direction < input_.dpad.size(); ++direction) {
        if (pulse(input_.dpad[direction])) state.buttons |= 1U << direction;
    }
    for (const auto& stick : input_.stick) {
        if (scanout < stick.first || scanout - stick.first >= stick.frames) continue;
        state.axes[0] = stick.x;
        state.axes[1] = stick.y;
    }
    if (state != last_input_) {
        ++input_packet_;
        if ((state.buttons & 0x10) && !(last_input_.buttons & 0x10)) ++start_presses_;
        if (state.pressure[0] && !last_input_.pressure[0]) ++confirm_presses_;
        if (state.pressure[1] && !last_input_.pressure[1]) ++b_presses_;
        last_input_ = state;
    }
    const auto output = arg(1);
    memory_.store(output, input_packet_);
    memory_.store(output + 4, state.buttons);
    for (unsigned i=0;i<state.pressure.size();++i) memory_.store(output + 6 + i, state.pressure[i]);
    for (unsigned i=0;i<state.axes.size();++i) memory_.store(output + 14 + i * 2, std::bit_cast<std::uint16_t>(state.axes[i]));
    return done(2, 0);
}

NativeFunction OfflineBoot::resolve_module(Cpu& cpu, Word caller) {
    // EF_LOGIC_CODE stores the loaded text base at +0x264 and clears it on release.
    constexpr Word text_field = 0x264;
    const auto address = cpu.eip;
    const auto field = logic_export_field(caller);
    const auto owner = cpu.registers[caller == logic_destructor_call ? eax : ecx];
    const auto active = [&](const ModuleInstance& instance) -> NativeFunction {
        const auto offset = address - instance.base;
        const auto functions=instance.module->functions;
        const auto found = std::ranges::lower_bound(functions, offset, {}, &CompiledFunction::address);
        return found != functions.end() && found->address == offset ? found->run : nullptr;
    };
    if (!field) {
        const auto instance_at=[&](Word pc) -> const ModuleInstance* {
            if (modules_.empty() || pc<modules_.front().base ||
                std::uint64_t(pc)>=std::uint64_t(modules_.back().base)+modules_.back().module->code_hex.size()/2) return nullptr;
            const auto& found=*std::prev(std::ranges::upper_bound(modules_,pc,{},&ModuleInstance::base));
            return found.contains(pc) ? &found : nullptr;
        };
        if (logic_setter(caller)) {
            const auto* target=instance_at(address);
            const auto receiver=cpu.registers[esi];
            if (!target || (caller==logic_message_call && memory_.load<Word>(receiver+0x0c)!=target->owner) ||
                memory_.load<Word>(target->owner+text_field)!=target->base ||
                !std::ranges::any_of(target->handlers,[&](const LogicHandler& h) {
                    return h.site==caller && h.offset==address-target->base;
                }))
                throw NativeBoundary(caller,"No matching logic callback registration for " + hex32(address));
        }
        if (const auto* source=instance_at(caller)) {
            const auto offset=caller-source->base;
            const auto rules=source->abi;
            if (!rules.empty() && offset>=rules.front().site && offset<=rules.back().site) {
                auto rule=std::ranges::lower_bound(rules,offset,{},&LogicAbiCall::site);
                if (rule!=rules.end() && rule->site==offset) {
                    const auto matches=[&](const LogicAbiCall& r) {
                        if (r.source==logic_unreachable || r.source==logic_unreferenced || r.source==logic_unset_field) return false;
                        if (r.source==logic_local_function || r.source==logic_field_function || r.source==logic_installed_callback)
                            return address-source->base==r.target;
                        const auto loaded_routine=[&](std::span<const LogicProvider> list) {
                            const auto* provider=instance_at(address);
                            if (!provider || memory_.load<Word>(provider->owner+text_field)!=provider->base) return false;
                            return std::ranges::any_of(list,[&](const LogicProvider& p) {
                                return p.object->functions.data()==provider->module->functions.data() && address-provider->base==p.offset;
                            });
                        };
                        if (r.source==logic_descriptor_callback) return loaded_routine(compiled_descriptor_callbacks);
                        if (r.source==logic_registered_callback)
                            return r.table<compiled_registered_callbacks.size() && loaded_routine(compiled_registered_callbacks[r.table]);
                        if (r.source==logic_saved_interface)
                            return memory_.load<Word>(logic_engine_api+r.slot)==address && address==r.target;
                        if (r.source==logic_entry_contract) {
                            // The caller's frame holds its return PC and the unmodified
                            // argument. That original call must pass a verified interface.
                            const Word frame=cpu.registers[ebp], ret=memory_.load<Word>(frame+4);
                            const auto* parent=instance_at(ret-1);
                            if (!parent || memory_.load<Word>(parent->owner+text_field)!=parent->base) return false;
                            const auto key=std::pair{ret-parent->base,r.slot};
                            const auto position=[](const LogicPassedInterface& a){return std::pair{a.return_site,a.argument};};
                            const auto passed=std::ranges::lower_bound(parent->arguments,key,{},position);
                            if (passed==parent->arguments.end() || position(*passed)!=key) return false;
                            const auto& api=*passed->definition;
                            const auto index=r.method/4;
                            return memory_.load<Word>(parent->base+passed->cell)==api.table &&
                                   memory_.load<Word>(frame+8+r.slot*4)==api.table &&
                                   memory_.load<Word>(logic_engine_api+api.slot)==api.getter &&
                                   index<api.methods.size() && api.methods[index] && address==api.methods[index] &&
                                   (!r.target || address==r.target) && memory_.load<Word>(api.table+r.method)==address;
                        }
                        if (r.source==logic_indexed_local) {
                            const Word table=source->base+r.table;
                            return cpu.registers[r.method]==r.slot && address-source->base==r.target &&
                                memory_.load<Word>(source->base+r.getter)==table && memory_.load<Word>(table+4*r.slot)==address;
                        }
                        if (r.source==logic_passed_argument) {
                            // The original EBP frame still contains the return PC
                            // and this unmodified argument. Look up its producer.
                            const Word frame=cpu.registers[ebp];
                            const auto input=[&]{return memory_.load<Word>(frame+8+r.slot*4);};
                            // The function reads this field from the original
                            // argument. Its particle-table target is known even
                            // when the calling object's return PC is unavailable.
                            if (r.table && input()==r.table &&
                                (memory_.load<Word>(logic_engine_api+logic_particle_interface_slot)!=r.getter ||
                                 address!=r.target || memory_.load<Word>(r.table+r.method)!=address)) return false;
                            const Word ret=memory_.load<Word>(frame+4);
                            const auto* parent=instance_at(ret-1);
                            if (!parent) return true;
                            const auto key=std::pair{ret-parent->base,r.slot};
                            const auto position=[](const LogicPassedInterface& a){return std::pair{a.return_site,a.argument};};
                            const auto passed=std::ranges::lower_bound(parent->arguments,key,{},position);
                            if (passed==parent->arguments.end() || position(*passed)!=key) return true;
                            const auto& api=*passed->definition;
                            if (memory_.load<Word>(parent->owner+text_field)!=parent->base ||
                                memory_.load<Word>(parent->base+passed->cell)!=api.table ||
                                input()!=api.table ||
                                memory_.load<Word>(logic_engine_api+api.slot)!=api.getter) return false;
                            const auto index=r.method/4;
                            if (index>=api.methods.size() || !api.methods[index]) return true;
                            return address==api.methods[index] && memory_.load<Word>(api.table+r.method)==address;
                        }
                        const auto engine_method=memory_.load<Word>(logic_engine_api+r.slot);
                        if (r.source==logic_root_argument) return engine_method==address && address==r.target;
                        if (r.table==logic_engine_api) return engine_method==address && address==r.target &&
                            memory_.load<Word>(source->base+r.source)==logic_engine_api;
                        if (engine_method!=r.getter) return false;
                        if (r.named==UINT32_MAX) return address==r.target &&
                            (r.source==logic_getter_result || memory_.load<Word>(source->base+r.source)==r.table) &&
                            memory_.load<Word>(r.table+r.method)==address;
                        const auto* provider=instance_at(address);
                        if (!provider || memory_.load<Word>(provider->owner+text_field)!=provider->base) return false;
                        const auto& method=compiled_named_methods[r.named];
                        if (!std::ranges::any_of(method.providers,[&](const LogicProvider& p) {
                            return p.object->functions.data()==provider->module->functions.data() && address-provider->base==p.offset;
                        })) return false;
                        const auto table=memory_.load<Word>(source->base+r.source);
                        return table>=guest_base && std::uint64_t(table)+method.field+4<=ram_end &&
                               memory_.load<Word>(table+method.field)==address;
                    };
                    while (rule!=rules.end() && rule->site==offset && !matches(*rule)) ++rule;
                    if (rule==rules.end() || rule->site!=offset || memory_.load<Word>(source->owner+text_field)!=source->base)
                        throw NativeBoundary(caller,std::format("{} call at +{} has no matching binding for {}",
                                             source->module->name,hex32(offset),hex32(address)));
                }
            }
        }
        if (const auto* target=instance_at(address); target && memory_.load<Word>(target->owner+text_field)==target->base) {
            const auto fn=active(*target);
            if (fn && recomp_options_ && !instance_at(caller))
                if (const auto host=recomp_options_->intercept(*target->module,target->base,address-target->base,fn)) return host;
            return fn;
        }
        return nullptr;
    }
    if (owner < guest_base || owner >= ram_end - text_field - 4 || memory_.load<Word>(owner+field) != address)
        return nullptr;
    if (caller!=logic_destructor_call && memory_.load<Word>(cpu.registers[esp]+4)!=logic_engine_api)
        return nullptr;
    std::string mismatch;
    std::size_t matched_bytes = 0;
    for (const auto& module : compiled_modules) {
        if (caller != module.registration_call || address < module.registration) continue;
        const auto base = address - module.registration;
        const auto size = module.code_hex.size() / 2;
        if (base < guest_base || base > ram_end || size > ram_end - base ||
            memory_.load<Word>(owner + text_field) != base) continue;
        const auto* loaded = static_cast<const std::byte*>(memory_.read_access(base, size));
        const auto nibble = [](char digit) { return digit <= '9' ? digit - '0' : digit - 'A' + 10; };
        auto relocation = module.relocations.begin();
        bool identical = true;
        for (std::size_t offset = 0; offset < size && identical;) {
            if (relocation != module.relocations.end() && relocation->offset == offset) {
                const auto expected = base + relocation->value;
                const auto actual = memory_.load<Word>(base + static_cast<Word>(offset));
                identical = actual == expected;
                if (!identical && (mismatch.empty() || offset > matched_bytes)) {
                    matched_bytes = offset;
                    mismatch = std::format("Loaded {} relocation at {} differs. Expected {}, found {}",
                        module.name, hex32(static_cast<Word>(offset)), hex32(expected), hex32(actual));
                }
                ++relocation;
                offset += 4;
            } else {
                const auto expected = 16 * nibble(module.code_hex[2 * offset]) + nibble(module.code_hex[2 * offset + 1]);
                identical = std::to_integer<int>(loaded[offset]) == expected;
                if (!identical && (mismatch.empty() || offset > matched_bytes)) {
                    matched_bytes = offset;
                    mismatch = std::format("Loaded {} instruction byte at {} differs. Expected {:02X}, found {:02X}",
                        module.name, hex32(static_cast<Word>(offset)), expected, std::to_integer<unsigned>(loaded[offset]));
                }
                ++offset;
            }
        }
        if (!identical) continue;
        std::erase_if(modules_, [&](const ModuleInstance& instance) {
            return instance.owner==owner || instance.base==base || memory_.load<Word>(instance.owner+text_field)!=instance.base;
        });
        const auto pos=std::ranges::lower_bound(modules_,base,{},&ModuleInstance::base);
        if ((pos!=modules_.begin() && std::prev(pos)->contains(base)) || (pos!=modules_.end() && size>pos->base-base))
            throw NativeBoundary(address,"Overlapping loaded logic objects");
        const auto policy=std::ranges::find_if(compiled_logic_abi,[&](const LogicAbiModule& abi) {
            return abi.object->functions.data()==module.functions.data();
        });
        const auto rules=policy==compiled_logic_abi.end()?std::span<const LogicAbiCall>{}:policy->calls;
        const auto arguments=policy==compiled_logic_abi.end()?std::span<const LogicPassedInterface>{}:policy->arguments;
        const auto handlers=policy==compiled_logic_abi.end()?std::span<const LogicHandler>{}:policy->handlers;
        return active(*modules_.insert(pos,{&module,base,owner,rules,arguments,handlers}));
    }
    if (!mismatch.empty()) throw NativeBoundary(address, std::move(mismatch));
    return nullptr;
}

std::string OfflineBoot::object_name(Word attributes, bool resolve) const {
    const auto name = memory_.load<Word>(attributes + 4);
    if (!name) return {};
    auto path = counted(name);
    const auto root = memory_.load<Word>(attributes);
    if (!path.starts_with('\\')) {
        if (const auto found = files_.find(root); found != files_.end() && found->second.directory) {
            path = found->second.path + '\\' + path;
        } else if (root == 0xFFFFFFFD || (root == 0 && path.size() > 1 && path[1] == ':')) {
            path = "\\??\\" + path;
        }
    }
    std::ranges::replace(path, '/', '\\');
    path = fold(std::move(path));
    for (unsigned depth = 0; depth < 16; ++depth) {
        path.erase(std::unique(path.begin(), path.end(), [](char a, char b) { return a == '\\' && b == '\\'; }), path.end());
        if (path.ends_with('\\')) path.pop_back();
        if (!resolve) return path;
        const auto link = std::ranges::find_if(links_, [&](const auto& entry) {
            const auto& key = entry.first;
            return path == key || (path.starts_with(key) && path[key.size()] == '\\');
        });
        if (link == links_.end()) return path;
        path = fold(link->second) + path.substr(link->first.size());
    }
    throw std::runtime_error("Guest symbolic links form a cycle");
}

Word OfflineBoot::open_file(Cpu& cpu, bool create) {
    const auto arg = [&](unsigned index) { return argument(cpu, index); };
    const auto path = object_name(arg(2));
    last_io_path_ = path;
    const auto access = arg(1), share = arg(create ? 6 : 4), options = arg(create ? 8 : 5), disposition = create ? arg(7) : 1;
    if (path.empty() || disposition > 5 || (options & 0x41) == 0x41) return bad_parameter;
    if (pending_deletions_.contains(path)) return delete_pending;
    for (const auto& [handle, open] : files_) {
        if (open.path == path && ((share_required(access) & ~open.share) || (share_required(open.access) & ~share)))
            return 0xC0000043; // STATUS_SHARING_VIOLATION
    }
    OpenFile file{path, {}, access, share};
    file.synchronous = (options & 0x30) != 0;
    file.delete_on_close = (options & 0x1000) != 0;
    if (file.delete_on_close && !(access & delete_access)) return bad_parameter;
    Word information = 1;
    if (path == cdrom || (path.starts_with(cdrom) && path[cdrom.size()] == '\\')) {
        if (!disc_) return no_disc;
        if ((access & 0x50010116U) || (disposition != 1 && disposition != 3)) return write_protected;
        const auto relative = path == cdrom ? std::string_view{} : std::string_view(path).substr(cdrom.size() + 1);
        file.disc_entry = disc_->lookup(relative);
        if (!file.disc_entry) return name_missing;
        // Skip intro movies: the movie object's play method (0x00050270) runs
        // the player at 0x0004FE40, which opens the file at 0x0001BCC0 and
        // returns at once when it cannot. The first request for each boot
        // movie is answered as missing, so the game goes on as if the disc
        // lacked it. Later requests for the same movie play it.
        if (window_ && window_->settings().skip_intro && !file.disc_entry->directory && boot_movie(relative) &&
            skipped_movies_.emplace(relative).second) return name_missing;
        file.directory = file.disc_entry->directory;
        if (recomp_options_ && !file.directory && file.disc_entry->size <= 4 * 1024 * 1024 && recomp_options_->extends(relative)) {
            const auto font_entry = disc_->lookup(RecompOptions::font_path(relative));
            if (font_entry && !font_entry->directory && font_entry->size <= 1024 * 1024) {
                std::vector<std::byte> original(file.disc_entry->size), font(font_entry->size);
                disc_->read(*file.disc_entry, 0, original);
                disc_->read(*font_entry, 0, font);
                if (auto extended = recomp_options_->text_table(original, font, relative))
                    file.overlay = std::make_shared<const std::vector<std::byte>>(std::move(*extended));
            }
        }
    } else if (path.starts_with(disk_prefix) && path.size() == disk_prefix.size() + 1 &&
               !path.ends_with('1') && scratch_files_.contains(path)) {
        file.raw = true;
        if (file.delete_on_close) return access_denied;
        if (options & 1) {
            const auto& data = scratch_files_.at(path);
            if (data.size() < 16 || u32(data, 0) != 0x58544146U) return 0xC000014F;
            file.directory = true;
        }
    } else if (path == disk || (path.starts_with(disk) && path[disk.size()] == '\\')) {
        if (file.delete_on_close && path == disk) return access_denied;
        const bool exists = directories_.contains(path) || scratch_files_.contains(path);
        const bool overwrite = disposition == 0 || disposition == 4 || disposition == 5;
        if (exists) {
            if (disposition == 2) return name_conflict;
            if (overwrite) {
                if (directories_.contains(path)) return 0xC00000BA;
                if (options & 1) return 0xC0000103;
                if (!(access & (disposition == 0 ? delete_access : write_data))) return access_denied;
            }
        } else {
            if (disposition == 1 || disposition == 4) return name_missing;
            const auto parent = path.substr(0, path.rfind('\\'));
            if (pending_deletions_.contains(parent)) return delete_pending;
            if (!directories_.contains(parent)) return 0xC000003A;
        }
        // AllocationSize reserves clusters only on creation or replacement.
        // Validate capacity before truncating an existing file.
        Word allocation = 0;
        if (create && (!exists || overwrite) && !(options & 1) && arg(4)) {
            const auto requested = memory_.load<std::uint64_t>(arg(4));
            if (requested > INT64_MAX) return bad_parameter;
            if (requested > file_limit) return 0xC000007F;
            allocation = align_up(static_cast<Word>(requested), disk_cluster);
        }
        if (!exists) {
            if (data_volume_used(path, (options & 1) != 0) + allocation > cache_capacity) return 0xC000007F;
            if (options & 1) directories_.insert(path);
            else scratch_files_.try_emplace(path);
            const auto now = system_time();
            file_times_.insert_or_assign(path, FileTimes{now, now, now, now});
            storage_changed(path);
            file.modified = true;
            information = 2;
        } else if (overwrite) {
            if (!can_allocate(path, allocation)) return 0xC000007F;
            scratch_files_.at(path).clear();
            file_reservations_.erase(path);
            file_written(file);
            information = disposition == 0 ? 0 : 3;
        }
        if (allocation) file_reservations_.insert_or_assign(path, allocation);
        file.directory = directories_.contains(path);
    } else if (path.starts_with(disk_prefix) && path.size() > disk_prefix.size() + 1 &&
               path[disk_prefix.size() + 1] == '\\' &&
               scratch_files_.contains(path.substr(0, disk_prefix.size() + 1))) {
        return name_missing;
    } else return name_missing;
    if (file.directory && (options & 0x40)) return 0xC00000BA;
    if (!file.directory && (options & 1)) return 0xC0000103;
    if (file.disc_entry && !file.directory && path.ends_with(".XMV"))
        graphics_.movie_opened(std::string_view(path).substr(cdrom.size()+1));
    const auto handle = new_handle();
    files_.emplace(handle, std::move(file));
    memory_.store(arg(0), handle);
    io_status(arg(3), 0, information);
    return 0;
}

Word OfflineBoot::set_file_disposition(const OpenFile& file, bool remove) {
    if (file.disc_entry) return write_protected;
    if (file.raw || file.path == disk || !(file.access & delete_access)) return access_denied;
    if (!remove) {
        pending_deletions_.erase(file.path);
        return 0;
    }
    if (file.directory) {
        const auto prefix = file.path + '\\';
        const auto folder = directories_.lower_bound(prefix);
        const auto child = scratch_files_.lower_bound(prefix);
        if ((folder != directories_.end() && folder->starts_with(prefix)) ||
            (child != scratch_files_.end() && child->first.starts_with(prefix))) {
            return 0xC0000101; // STATUS_DIRECTORY_NOT_EMPTY
        }
    }
    if (std::ranges::any_of(files_, [&](const auto& entry) {
        const auto& other = entry.second;
        return &other != &file && other.path == file.path && !(other.share & share_delete);
    })) return 0xC0000043; // STATUS_SHARING_VIOLATION
    pending_deletions_.insert(file.path);
    return 0;
}

void OfflineBoot::service(unsigned ordinal, Cpu& cpu) {
    const auto arg = [&](unsigned index) { return argument(cpu, index); };
    switch (ordinal) {
    case 2: {
        const auto option = arg(1), parameter = arg(2);
        if (option == 6) memory_.store<Word>(arg(3), 0x00400101 | (window_ && window_->settings().widescreen() ? 0x10000 : 0)); // NTSC-M at 60 Hz.
        else if (option == 11 && parameter <= 5) flicker_filter_ = parameter;
        else if (option == 14) luma_filter_ = parameter != 0;
        else break;
        return finish(cpu, 4);
    }
    case 129: case 160: case 161: {
        const auto address = cpu.fs_base + 0x24;
        const auto previous = memory_.load<std::uint8_t>(address);
        const auto level = ordinal == 129 ? 2 : static_cast<std::uint8_t>(cpu.registers[ecx]);
        if (level > 31 || (ordinal == 161 ? level > previous : level < previous)) break;
        memory_.store<std::uint8_t>(address, level);
        if (ordinal != 161) cpu.registers[eax] = (cpu.registers[eax] & 0xFFFFFF00U) | previous;
        return finish(cpu, 0);
    }
    case 23: case 180: {
        const auto allocation = allocations_.find(arg(0) & 0x7FFFFFFFU);
        return finish(cpu, 1, allocation == allocations_.end() ? 0 : allocation->second);
    }
    case 165: case 166: case 15: {
        const auto size = arg(0);
        const auto alignment = ordinal == 166 && arg(3) ? arg(3) : page;
        if (!size || size > ram_end || alignment > ram_end || !std::has_single_bit(alignment)) {
            return finish(cpu, ordinal == 166 ? 5 : ordinal == 15 ? 2 : 1, 0);
        }
        const auto rounded = align_up(size, page);
        const auto low = ordinal == 166 ? arg(1) : 0U;
        const auto high = ordinal == 166 ? arg(2) : UINT32_MAX;
        if (low >= stack_bottom_) return finish(cpu, 5, 0);
        const auto first = align_up(std::max(low, arena_start_), std::max(alignment, page));
        const auto base = reserve(0, rounded, std::max(alignment, page), first, high);
        return finish(cpu, ordinal == 166 ? 5 : ordinal == 15 ? 2 : 1, base ? base | 0x80000000U : 0);
    }
    case 171: case 17:
        if (!release_allocation(arg(0) & 0x7FFFFFFFU)) break;
        return finish(cpu, 1);
    case 327: case 328: {
        const auto pointer = arg(0);
        const auto sections = image_.sections();
        const auto section = std::ranges::find(sections, pointer, &Section::header);
        if (section == sections.end()) return finish(cpu, 1, bad_parameter);
        const bool acquire = ordinal == 327;
        const bool changed = image_.change_section_reference(*section, guest_base, ram_, acquire);
        if (changed && memory_.load<Word>(pointer + 24) == (acquire ? 1U : 0U)) set_section_access(*section, acquire);
        return finish(cpu, 1, changed ? 0 : bad_parameter);
    }
    case 279: {
        auto a = counted(arg(0)), b = counted(arg(1));
        if (arg(2)) {
            a = fold(std::move(a));
            b = fold(std::move(b));
        }
        return finish(cpu, 3, a == b);
    }
    case 260: { // RtlAnsiStringToUnicodeString
        const auto destination = arg(0), source = arg(1);
        if (!destination || !source) return finish(cpu, 3, bad_parameter);
        const auto length = memory_.load<std::uint16_t>(source);
        const Word bytes = 2U * length;
        if (bytes + 2 > UINT16_MAX) return finish(cpu, 3, 0xC00000F0);
        const auto input = memory_.load<Word>(source + 4);
        if (length) memory_.read_access(input, length);
        auto buffer = memory_.load<Word>(destination + 4);
        memory_.store<std::uint16_t>(destination, static_cast<std::uint16_t>(bytes));
        if (arg(2)) {
            buffer = reserve(0, align_up(bytes + 2, page));
            memory_.store<std::uint16_t>(destination + 2, static_cast<std::uint16_t>(bytes + 2));
            memory_.store(destination + 4, buffer ? buffer | 0x80000000U : 0);
            if (!buffer) return finish(cpu, 3, no_memory);
        } else if (bytes + 2 > memory_.load<std::uint16_t>(destination + 2)) {
            return finish(cpu, 3, 0x80000005); // STATUS_BUFFER_OVERFLOW
        }
        memory_.access(buffer, bytes + 2);
        for (Word i=0;i<length;++i) memory_.store<std::uint16_t>(buffer + 2*i, memory_.load<std::uint8_t>(input + i));
        memory_.store<std::uint16_t>(buffer + bytes, 0);
        return finish(cpu, 3, 0);
    }
    case 335: case 336: case 337: {
        Sha1 sha;
        const auto context = memory_.access(arg(0),sizeof(sha));
        if (ordinal == 335) sha.reset();
        else {
            std::memcpy(&sha,context,sizeof(sha));
            if (ordinal == 336 && arg(2)) sha.update(Bytes(static_cast<const std::byte*>(memory_.read_access(arg(1),arg(2))),arg(2)));
            if (ordinal == 337) {
                const auto digest = sha.finish();
                std::memcpy(memory_.access(arg(1),digest.size()),digest.data(),digest.size());
            }
        }
        std::memcpy(context,&sha,sizeof(sha));
        return finish(cpu, ordinal == 335 ? 1 : ordinal == 336 ? 3 : 2);
    }
    case 340: {
        const auto input = [&](unsigned pointer, unsigned length, Word limit = UINT32_MAX) {
            const auto size = std::min(arg(length),limit);
            return size ? Bytes(static_cast<const std::byte*>(memory_.read_access(arg(pointer),size)),size) : Bytes{};
        };
        const auto digest = xbox_hmac(input(0,1,64),input(2,3),input(4,5));
        std::memcpy(memory_.access(arg(6),digest.size()),digest.data(),digest.size());
        return finish(cpu, 7);
    }
    case 128:
        memory_.store(arg(0), system_time());
        return finish(cpu, 1);
    case 99: {
        if (!arg(2)) break;
        wait(cpu, arg(2), [] { return false; });
        return finish(cpu, 3, 0);
    }
    case 305: {
        const auto time = memory_.load<std::uint64_t>(arg(0));
        const auto fields = host::utc_fields(time);
        if (!fields) break;
        const std::uint16_t packed[]{fields->year, fields->month, fields->day, fields->hour,
                                     fields->minute, fields->second, fields->millisecond, fields->weekday};
        std::memcpy(memory_.access(arg(1), sizeof(packed)), packed, sizeof(packed));
        return finish(cpu, 2);
    }
    case 149: {
        const auto timer = arg(0);
        const auto raw = std::uint64_t{arg(1)} | (std::uint64_t{arg(2)} << 32);
        const auto due = due_time(raw);
        if (arg(3)) memory_.access(arg(3), 28);
        const auto was_set = timers_.contains(timer);
        timers_.insert_or_assign(timer, Timer{due, arg(3)});
        memory_.store<std::uint8_t>(timer + 3, 1);
        memory_.store<Word>(timer + 4, 0);
        memory_.store(timer + 16, due);
        memory_.store(timer + 32, arg(3));
        return finish(cpu, 4, was_set);
    }
    case 119: return finish(cpu, 3, queue_dpc(arg(0), arg(1), arg(2)));
    case 137: {
        const auto address = arg(0);
        const bool queued = std::erase(dpcs_, address) != 0;
        if (queued) memory_.store<std::uint8_t>(address + 2, 0);
        return finish(cpu, 1, queued);
    }
    case 97: {
        const bool was_set = timers_.erase(arg(0)) != 0;
        memory_.store<std::uint8_t>(arg(0) + 3, 0);
        return finish(cpu, 1, was_set);
    }
    case 24: { // Offline NTSC-M retail profile, matching the reference boot.
        std::optional<Word> value;
        switch (arg(0)) {
        case 7: value = language_; break;
        case 0x104: value = 1; break;
        case 8: value = window_ && window_->settings().widescreen() ? 0x10000 : 0; break;
        case 9: case 10: case 17: value = 0; break;
        case 0x103: value = 0x00400100; break;
        }
        if (!value) return finish(cpu, 5, name_missing);
        if (arg(4)) memory_.store<Word>(arg(4), 4);
        if (arg(3) < 4) return finish(cpu, 5, 0xC0000023);
        if (arg(1)) memory_.store<Word>(arg(1), 4);
        memory_.store(arg(2), *value);
        return finish(cpu, 5, 0);
    }
    case 301: {
        const auto error = host::dos_error(arg(0));
        if (!error) break;
        return finish(cpu, 1, *error);
    }
    case 312:
        return unwind_guest(cpu, memory_, arg(0), arg(1), arg(2), arg(3));
    case 255: { // PsCreateSystemThreadEx
        if (!arg(0) || arg(1) || arg(8)) break;
        auto& thread = create(arg(5), arg(6), arg(9), arg(2), arg(3), arg(7) != 0);
        const Word handle = new_handle();
        handles_.emplace(handle, &thread);
        memory_.store(arg(0), handle);
        if (arg(4)) memory_.store(arg(4), thread.id);
        return finish(cpu, 10, 0);
    }
    case 258: throw ThreadExit{arg(0)};
    case 187: { // NtClose
        if (const auto file = files_.find(arg(0)); file != files_.end()) {
            if (file->second.delete_on_close) set_file_disposition(file->second, true);
            const bool modified = file->second.modified;
            auto path = std::move(file->second.path);
            files_.erase(file);
            const bool deleted = pending_deletions_.contains(path) && std::ranges::none_of(files_, [&](const auto& entry) {
                return entry.second.path == path;
            });
            if (deleted) {
                pending_deletions_.erase(path);
                scratch_files_.erase(path);
                directories_.erase(path);
                file_reservations_.erase(path);
                file_times_.erase(path);
                storage_changed(path);
                last_io_path_ = path;
                trace_io(cpu, ordinal, 0, 0, 0);
            }
            // Only a failed commit leaves changes behind for a close that made none.
            if (storage_dirty_ && !storage_writes_open() &&
                (((modified || deleted) && persistent_path(path)) || interrupt_time() >= storage_retry_)) commit_storage();
            return finish(cpu, 1, 0);
        }
        if (const auto h = handles_.find(arg(0)); h != handles_.end()) {
            auto* thread = h->second;
            handles_.erase(h);
            retire_thread(*thread);
            return finish(cpu,1,0);
        }
        return finish(cpu, 1, (link_handles_.erase(arg(0)) ||
                              events_.erase(arg(0))) ? 0 : bad_handle);
    }
    case 189: {
        if (!arg(0) || arg(2) > 1) return finish(cpu, 4, bad_parameter);
        const auto name = arg(1) ? object_name(arg(1), false) : std::string{};
        std::shared_ptr<Event> event;
        if (!name.empty()) {
            const auto existing = std::ranges::find_if(events_, [&](const auto& pair) {
                return pair.second->name == name;
            });
            if (existing != events_.end()) event = existing->second;
        }
        const Word status = event ? 0x40000000 : 0;
        if (!event) event = std::make_shared<Event>(Event{name, arg(2) == 1, (arg(3) & 0xFF) != 0});
        const auto handle = new_handle();
        memory_.store(arg(0), handle);
        events_.emplace(handle, std::move(event));
        return finish(cpu, 4, status);
    }
    case 186: case 225: {
        const auto found = events_.find(arg(0));
        const auto count = ordinal == 225 ? 2 : 1;
        if (found == events_.end()) return finish(cpu, count, bad_handle);
        const auto previous = std::exchange(found->second->signaled, ordinal == 225);
        if (ordinal == 225 && arg(1)) memory_.store<Word>(arg(1), previous);
        return finish(cpu, count, 0);
    }
    case 108: {
        const auto object = arg(0);
        if (arg(1) > 1) break;
        memory_.store<Word>(object, (4U << 16) | arg(1));
        memory_.store<Word>(object + 4, (arg(2) & 0xFF) != 0);
        memory_.store(object + 8, object + 8);
        memory_.store(object + 12, object + 8);
        return finish(cpu, 3);
    }
    case 138: case 145: {
        const auto object = arg(0);
        const auto type = memory_.load<std::uint8_t>(object);
        if (type > 1 || (ordinal == 145 && (arg(2) & 0xFF))) break;
        const auto previous = memory_.load<Word>(object + 4);
        memory_.store<Word>(object + 4, ordinal == 145);
        return finish(cpu, ordinal == 145 ? 3 : 1, previous);
    }
    case 190: case 202: {
        const auto result = open_file(cpu, ordinal == 190);
        if (result) io_status(arg(3), result);
        trace_io(cpu, ordinal, result, arg(ordinal == 190 ? 8 : 5), memory_.load<Word>(arg(3) + 4));
        return finish(cpu, ordinal == 190 ? 9 : 6, result);
    }
    case 198: { // NtFlushBuffersFile
        const auto file = files_.find(arg(0));
        auto result = file == files_.end() ? bad_handle : 0U;
        if (!result && persistent_path(file->second.path) && !commit_storage()) result = 0xC0000185; // STATUS_IO_DEVICE_ERROR
        io_status(arg(1), result);
        return finish(cpu, 2, result);
    }
    case 207: { // NtQueryDirectoryFile returns one Xbox directory entry per call.
        const auto file = files_.find(arg(0));
        const auto event = events_.find(arg(1));
        const auto info = arg(7), output = arg(5), length = arg(6);
        if (arg(2) || (info != 1 && info != 12)) break;
        Word result = 0, bytes = 0;
        if (file == files_.end() || (arg(1) && event == events_.end())) result = bad_handle;
        else if (!file->second.directory) result = 0xC0000103;
        else {
            auto& opened = file->second;
            if (!opened.listing_loaded || (arg(9) & 0xFF)) {
                opened.listing.clear();
                const auto pattern = arg(8) ? fold(counted(arg(8))) : "*";
                const auto add = [&](std::string_view name, Word size, Word allocation, bool directory, FileTimes times) {
                    if (directory_match(pattern,fold(std::string(name)))) {
                        if (opened.listing.size() >= 4096) throw std::runtime_error("Guest directory listing exceeds its limit");
                        opened.listing.push_back({std::string(name),size,allocation,directory,times});
                    }
                };
                if (opened.disc_entry) {
                    disc_->visit_directory(*opened.disc_entry,[&](std::string_view name, DiscEntry member) {
                        add(name,member.size,align_up(member.size,2048),member.directory,{});
                        return true;
                    });
                } else {
                    const auto prefix = opened.path + '\\';
                    const auto name = [&](std::string_view path) { return path.substr(prefix.size()); };
                    for (auto item=directories_.lower_bound(prefix);item != directories_.end() && item->starts_with(prefix);++item) {
                        if (!name(*item).contains('\\')) add(name(*item),0,0,true,file_times(*item));
                    }
                    for (auto item=scratch_files_.lower_bound(prefix);item != scratch_files_.end() && item->first.starts_with(prefix);++item) {
                        if (!name(item->first).contains('\\')) {
                            const auto size = static_cast<Word>(item->second.size());
                            add(name(item->first), size, allocated_size(item->first, size), false, file_times(item->first));
                        }
                    }
                }
                std::ranges::sort(opened.listing,{},&DirectoryItem::name);
                opened.listing_position = 0;
                opened.listing_loaded = true;
            }
            if (opened.listing_position == opened.listing.size()) result = 0x80000006;
            else {
                const auto& item = opened.listing[opened.listing_position];
                const Word header = info == 1 ? 64 : 12;
                const auto name_bytes = static_cast<Word>(item.name.size());
                bytes = align_up(header + name_bytes,8);
                if (bytes > length) { result=0x80000005; bytes=0; }
                else {
                    std::memset(memory_.access(output,bytes),0,bytes);
                    memory_.store(output+4,static_cast<Word>(opened.listing_position++));
                    if (info == 1) {
                        std::memcpy(memory_.access(output+8, sizeof(item.times)), &item.times, sizeof(item.times));
                        memory_.store<std::uint64_t>(output+40,item.directory ? 0 : item.size);
                        memory_.store<std::uint64_t>(output+48,item.directory ? 0 : item.allocation);
                        memory_.store<Word>(output+56,(item.directory ? 0x10 : 0x80) | (opened.disc_entry ? 1 : 0));
                        memory_.store(output+60,name_bytes);
                    } else memory_.store(output+8,name_bytes);
                    std::memcpy(memory_.access(output+header,name_bytes),item.name.data(),name_bytes);
                }
            }
        }
        if (arg(1) && event != events_.end()) event->second->signaled = true;
        io_status(arg(4),result,bytes);
        return finish(cpu,10,result);
    }
    case 218: { // NtQueryVolumeInformationFile
        const auto file = files_.find(arg(0));
        const auto info = arg(4);
        const Word result = file == files_.end() ? bad_handle : arg(3) < 24 ? 0xC0000023 : 0;
        if (info != 1 && info != 3) break;
        if (!result) {
            const auto out = arg(2);
            const bool cd = file->second.disc_entry.has_value();
            const auto& opened = file->second;
            const auto& data = opened.raw ? scratch_files_.at(opened.path) : kernel_;
            const bool fatx = !opened.raw || (data.size() >= 16 && u32(data, 0) == 0x58544146U);
            if (!fatx) {
                io_status(arg(1), 0xC000014F);
                trace_io(cpu, ordinal, 0xC000014F, info, data.size() < 4 ? 0 : u32(data, 0));
                return finish(cpu, 5, 0xC000014F);
            }
            last_io_path_ = opened.path;
            if (info == 1) {
                // Unlabeled volume. FATX stores the serial in its superblock.
                const Word serial = opened.raw ? u32(data, 4) : cd ? 0U : storage_volume_serial_;
                std::memset(memory_.access(out, 24), 0, 24);
                memory_.store(out + 8, serial);
                trace_io(cpu, ordinal, 0, info, 24);
            } else {
                const auto sectors = opened.raw ? u32(data, 8) : 32U;
                if (!std::has_single_bit(sectors) || sectors > 128) {
                    io_status(arg(1), 0xC000014F);
                    return finish(cpu, 5, 0xC000014F);
                }
                const std::uint64_t cluster_bytes = sectors * 512ULL;
                std::uint64_t units = cd ? disc_->size() / 2048 :
                    (opened.raw ? cache_capacity : data_partition_bytes) / cluster_bytes;
                std::uint64_t free = 0;
                if (opened.raw) {
                    // FATX entry zero is reserved. Unwritten parts of the sparse table are zero.
                    const auto width = units + 1 < 0xFFF0 ? 2U : 4U;
                    const auto data_start = 4096 + align_up(static_cast<Word>((units + 1) * width), 4096);
                    units = (cache_capacity - data_start) / cluster_bytes;
                    free = units;
                    for (std::uint64_t i = 1; i <= units && 4096 + (i + 1) * width <= data.size(); ++i) {
                        const auto at = static_cast<std::size_t>(4096 + i * width);
                        if (width == 2 ? u16(data, at) : u32(data, at)) --free;
                    }
                } else if (!cd) free = data_volume_free() / cluster_bytes;
                memory_.store(out, units);
                memory_.store(out + 8, free);
                memory_.store<Word>(out + 16, cd ? 1 : sectors);
                memory_.store<Word>(out + 20, cd ? 2048 : 512);
                trace_io(cpu, ordinal, 0, info, (cd ? 1 : sectors) * (cd ? 2048 : 512));
            }
        }
        io_status(arg(1), result, result ? 0 : 24);
        return finish(cpu, 5, result);
    }
    case 196: case 200: {
        const auto file = files_.find(arg(0));
        if (file == files_.end() || !file->second.raw || arg(1) || arg(2)) break;
        const auto request = arg(5), output = arg(8);
        Word length = 0;
        if (ordinal == 196 && request == 0x70000) {
            length = 24;
            if (arg(9) < length) break;
            std::memset(memory_.access(output, length), 0, length);
            memory_.store<std::uint64_t>(output, cache_capacity / 512);
            memory_.store<Word>(output + 8, 12);
            memory_.store<Word>(output + 12, 1);
            memory_.store<Word>(output + 16, 1);
            memory_.store<Word>(output + 20, 512);
        } else if (ordinal == 196 && request == 0x74004) {
            length = 32;
            if (arg(9) < length) break;
            std::memset(memory_.access(output, length), 0, length);
            memory_.store<std::uint64_t>(output + 8, cache_capacity);
        } else if (!(ordinal == 200 && request == 0x90020)) break;
        io_status(arg(4), 0, length);
        trace_io(cpu, ordinal, 0, request, length);
        return finish(cpu, 10, 0);
    }
    case 211: { // NtQueryInformationFile
        const auto file = files_.find(arg(0));
        const auto info = arg(4);
        Word length;
        if (info == 4) length = 40;
        else if (info == 5) length = 24;
        else if (info == 6 || info == 14) length = 8;
        else if (info == 34) length = 56;
        else break;
        const Word result = file == files_.end() ? bad_handle : arg(3) < length ? 0xC0000023 : 0;
        if (!result) {
            const auto out = arg(2);
            auto& opened = file->second;
            const auto bytes = opened.directory ? std::uint64_t{0} :
                opened.overlay ? opened.overlay->size() : opened.disc_entry ? opened.disc_entry->size : scratch_files_.at(opened.path).size();
            const std::uint64_t allocated = opened.disc_entry ? (bytes + 2047) & ~2047ULL :
                allocated_size(opened.path, static_cast<Word>(bytes));
            std::memset(memory_.access(out, length), 0, length);
            if (info == 14) memory_.store(out, opened.offset);
            else if (info == 6) {
                Sha1 hash;
                hash.reset();
                hash.update(std::as_bytes(std::span(opened.path)));
                const auto digest = hash.finish();
                memory_.store(out, (std::uint64_t{u32(digest, 4)} << 32) | u32(digest, 0));
            } else if (info == 4 || info == 34) {
                const auto times = file_times(opened.path);
                std::memcpy(memory_.access(out, sizeof(times)), &times, sizeof(times));
                const Word attributes = (opened.directory ? 0x10U : 0x80U) | (opened.disc_entry ? 1U : 0U);
                if (info == 34) {
                    memory_.store(out + 32, allocated);
                    memory_.store(out + 40, bytes);
                    memory_.store(out + 48, attributes);
                } else memory_.store(out + 32, attributes);
            } else {
                memory_.store(out, allocated);
                memory_.store(out + 8, bytes);
                memory_.store<Word>(out + 16, 1);
                memory_.store<std::uint8_t>(out + 20, pending_deletions_.contains(opened.path));
                memory_.store<std::uint8_t>(out + 21, opened.directory);
            }
            if ((info == 6 || info == 34) && persistent_path(opened.path)) {
                last_io_path_ = opened.path;
                trace_io(cpu, ordinal, 0, info, length);
            }
        }
        io_status(arg(1), result, result ? 0 : length);
        return finish(cpu, 5, result);
    }
    case 226: { // NtSetInformationFile
        const auto file = files_.find(arg(0));
        if (file == files_.end()) {
            io_status(arg(1), bad_handle);
            return finish(cpu, 5, bad_handle);
        }
        const auto info = arg(4);
        auto& opened = file->second;
        Word result = 0;
        if (info == 13) {
            result = arg(3) < 1 ? info_length_mismatch :
                set_file_disposition(opened, memory_.load<std::uint8_t>(arg(2)) != 0);
        } else if (info == 14 || info == 19 || info == 20) {
            if (arg(3) < 8) result = info_length_mismatch;
            else {
                const auto size = memory_.load<std::uint64_t>(arg(2));
                if (size > INT64_MAX) result = bad_parameter;
                else if (info == 14) opened.offset = size;
                else if (opened.directory) result = bad_parameter;
                else if (opened.disc_entry) result = write_protected;
                else if (!(opened.access & 0x50000002U)) result = access_denied;
                else if (size > (opened.raw ? cache_capacity : file_limit) ||
                         (!opened.raw && !can_allocate(opened.path, static_cast<Word>(size)))) result = 0xC000007F; // STATUS_DISK_FULL
                else {
                    const auto requested = static_cast<Word>(size);
                    auto& data = scratch_files_.at(opened.path);
                    // Allocation growth reserves space. Only EOF growth adds bytes.
                    if (requested != data.size() && (info == 20 || requested < data.size())) {
                        data.resize(requested);
                        file_written(opened);
                    }
                    if (info == 19) {
                        const auto allocation = align_up(requested, disk_cluster);
                        if (allocation == align_up(static_cast<Word>(data.size()), disk_cluster))
                            file_reservations_.erase(opened.path);
                        else file_reservations_.insert_or_assign(opened.path, allocation);
                    }
                }
            }
        } else if (info == 4 && arg(3) >= 36 && !opened.disc_entry) {
            const auto attributes = memory_.load<Word>(arg(2) + 32);
            if (attributes && attributes != 0x80 && attributes != 0x10) break;
            auto times = file_times(opened.path);
            std::uint64_t* fields[]{&times.created, &times.accessed, &times.written, &times.changed};
            bool changed = false;
            for (Word i = 0; i < std::size(fields); ++i) {
                const auto value = memory_.load<std::uint64_t>(arg(2) + 8 * i);
                if (!value || value > INT64_MAX || value == *fields[i]) continue;
                *fields[i] = value;
                changed = true;
            }
            if (changed) {
                file_times_.insert_or_assign(opened.path, times);
                opened.modified = true;
                storage_changed(opened.path);
            }
        } else break;
        io_status(arg(1), result);
        last_io_path_ = opened.path;
        trace_io(cpu, ordinal, result, info, 0);
        return finish(cpu, 5, result);
    }
    case 219: {
        const auto file = files_.find(arg(0));
        const bool valid = file != files_.end() && !file->second.directory;
        if (arg(2)) break;
        const auto event = events_.find(arg(1));
        if (arg(1) && event == events_.end()) return finish(cpu, 8, bad_handle);
        Word bytes = 0, result = valid ? 0 : bad_handle;
        std::optional<std::uint64_t> file_offset;
        if (valid && !(file->second.access & read_data)) result = access_denied;
        else if (valid) {
            auto& opened = file->second;
            file_offset = opened.position(arg(7) ? memory_.load<std::uint64_t>(arg(7)) : OpenFile::current_position, false, 0);
            const auto size = opened.overlay ? opened.overlay->size() : opened.disc_entry ? opened.disc_entry->size : scratch_files_.at(opened.path).size();
            last_io_path_ = opened.path;
            if (!file_offset) result = bad_parameter;
            else if (*file_offset >= size && arg(6)) result = end_of_file;
            else if (arg(6)) {
                const auto offset = *file_offset;
                bytes = static_cast<Word>(std::min<std::uint64_t>(arg(6), size - offset));
                auto output = std::span(static_cast<std::byte*>(memory_.access(arg(5), bytes)), bytes);
                if (opened.overlay) std::memcpy(output.data(), opened.overlay->data() + offset, bytes);
                else if (opened.disc_entry) disc_->read(*opened.disc_entry, offset, output);
                else std::memcpy(output.data(), scratch_files_.at(opened.path).data() + offset, bytes);
                if (opened.synchronous) opened.offset = offset + bytes;
            }
        }
        io_status(arg(4), result, bytes);
        if (valid && event != events_.end()) event->second->signaled = true;
        trace_io(cpu, ordinal, result, arg(7) ? memory_.load<Word>(arg(7)) : UINT32_MAX, bytes, file_offset);
        return finish(cpu, 8, result);
    }
    case 236: {
        const auto file = files_.find(arg(0));
        if (arg(2)) break;
        const auto event = events_.find(arg(1));
        if (arg(1) && event == events_.end()) return finish(cpu, 8, bad_handle);
        Word bytes = 0, result = bad_handle;
        if (file != files_.end() && !file->second.directory) {
            auto& opened = file->second;
            last_io_path_ = opened.path;
            result = write_protected;
            if (!opened.disc_entry && !(opened.access & (write_data | append_data))) result = access_denied;
            else if (!opened.disc_entry) {
                auto& data = scratch_files_.at(opened.path);
                const auto requested = arg(7) ? memory_.load<std::uint64_t>(arg(7)) : OpenFile::current_position;
                const auto offset = opened.position(requested, true, data.size());
                const auto limit = opened.raw ? cache_capacity : file_limit;
                result = 0;
                if (!offset) result = bad_parameter;
                else if (*offset > limit || arg(6) > limit - *offset ||
                         (arg(6) && !opened.raw && !can_allocate(opened.path, static_cast<Word>(*offset + arg(6)))))
                    result = 0xC000007F; // STATUS_DISK_FULL
                else if (arg(6)) {
                    bytes = arg(6);
                    const auto input = memory_.read_access(arg(5), bytes);
                    if (*offset + bytes > data.size()) data.resize(static_cast<std::size_t>(*offset + bytes));
                    std::memcpy(data.data() + *offset, input, bytes);
                    if (opened.synchronous) opened.offset = *offset + bytes;
                    file_written(opened);
                }
            }
        }
        io_status(arg(4), result, bytes);
        if (file != files_.end() && !file->second.directory && event != events_.end()) event->second->signaled = true;
        trace_io(cpu, ordinal, result, arg(7) ? memory_.load<Word>(arg(7)) : UINT32_MAX, bytes);
        return finish(cpu, 8, result);
    }
    case 233: case 234: {
        const unsigned count = ordinal == 233 ? 3 : 4;
        const auto handle = arg(0), timeout = arg(count - 1);
        if (const auto event = events_.find(handle); event != events_.end()) {
            const auto object = event->second;
            const auto result = wait(cpu, timeout, [&] { return object->signaled; });
            if (!result && object->auto_reset) object->signaled = false;
            return finish(cpu, count, result);
        }
        if (const auto thread = handles_.find(handle); thread != handles_.end()) {
            auto* target = thread->second;
            ++target->waiters;
            const auto result = wait(cpu,timeout,[target]{return target->exited;});
            --target->waiters;
            retire_thread(*target);
            return finish(cpu,count,result);
        }
        return finish(cpu, count, bad_handle);
    }
    case 159: {
        const auto object = arg(0);
        const auto type = memory_.load<std::uint8_t>(object);
        if (type > 1 && type != 6 && type != 8 && type != 9) break;
        const auto next_signal = graphics_.ready() && object == GuestGraphics::vblank_event ? graphics_.next_vblank() : UINT64_MAX;
        Thread* target = nullptr;
        if (type == 6) {
            auto found = std::ranges::find_if(threads_,[&](const Thread& t){return t.stack_bytes && t.object == object;});
            if (found != threads_.end()) { target = &*found; ++target->waiters; }
        }
        const auto result = wait(cpu, arg(4), [&] { return memory_.load<Word>(object + 4) != 0; }, next_signal);
        if (target) { --target->waiters; retire_thread(*target); }
        if (!result && (type == 1 || type == 9)) memory_.store<Word>(object + 4, 0);
        return finish(cpu, 5, result);
    }
    case 47: { // HalRegisterShutdownNotification
        const auto registration = arg(0);
        memory_.access(registration, 16);
        std::erase(shutdown_registrations_, registration);
        if (arg(1)) shutdown_registrations_.push_back(registration);
        std::ranges::stable_sort(shutdown_registrations_, {}, [&](Word address) {
            return -static_cast<std::int64_t>(std::bit_cast<std::int32_t>(memory_.load<Word>(address + 4)));
        });
        auto previous = shutdown_list;
        for (const auto item : shutdown_registrations_) {
            const auto link = item + 8;
            memory_.store(previous, link);
            memory_.store(link + 4, previous);
            previous = link;
        }
        memory_.store(previous, shutdown_list);
        memory_.store(shutdown_list + 4, previous);
        return finish(cpu, 2);
    }
    case 67: {
        auto name = fold(counted(arg(0)));
        auto target = counted(arg(1));
        if (!name.starts_with('\\') || !target.starts_with('\\')) return finish(cpu, 2, bad_parameter);
        return finish(cpu, 2, links_.emplace(std::move(name), std::move(target)).second ? 0 : name_conflict);
    }
    case 69: return finish(cpu, 1, links_.erase(fold(counted(arg(0)))) ? 0 : name_missing);
    case 203: {
        const auto found = links_.find(object_name(arg(1), false));
        if (found == links_.end()) return finish(cpu, 2, name_missing);
        const auto handle = new_handle();
        link_handles_.emplace(handle, found->second);
        memory_.store(arg(0), handle);
        return finish(cpu, 2, 0);
    }
    case 215: {
        const auto found = link_handles_.find(arg(0));
        if (found == link_handles_.end()) return finish(cpu, 3, bad_handle);
        const auto& target = found->second;
        const auto output = arg(1), length = static_cast<Word>(target.size());
        const auto maximum = memory_.load<std::uint16_t>(output + 2);
        if (arg(2)) memory_.store(arg(2), length);
        if (maximum < length) return finish(cpu, 3, 0xC0000023);
        const auto size = std::min<Word>(maximum, length + 1);
        std::memcpy(memory_.access(memory_.load<Word>(output + 4), size), target.c_str(), size);
        memory_.store<std::uint16_t>(output, static_cast<std::uint16_t>(length));
        return finish(cpu, 3, 0);
    }
    case 289: {
        const auto source = arg(1);
        std::uint16_t length = 0;
        if (source) while (length < 65534 && memory_.load<std::uint8_t>(source + length)) ++length;
        memory_.store(arg(0), length);
        memory_.store<std::uint16_t>(arg(0) + 2, source ? length + 1 : 0);
        memory_.store(arg(0) + 4, source);
        return finish(cpu, 2);
    }
    case 107: case 113: {
        const auto address = arg(0);
        const bool timer = ordinal == 113;
        const auto kind = arg(1);
        if (timer && kind > 1) break;
        memory_.fill_elements<Word>(address, 0, timer ? 10 : 7, false);
        memory_.store<std::uint16_t>(address, timer ? 8 + kind : 19);
        if (timer) {
            timers_.erase(address);
            memory_.store<std::uint8_t>(address + 2, 10);
            memory_.store(address + 8, address + 8);
            memory_.store(address + 12, address + 8);
            memory_.store(address + 24, address + 24);
            memory_.store(address + 28, address + 24);
        } else {
            memory_.store(address + 4, address + 4);
            memory_.store(address + 8, address + 4);
            memory_.store(address + 12, kind);
            memory_.store(address + 16, arg(2));
        }
        return finish(cpu, timer ? 2 : 3);
    }
    case 184: { // NtAllocateVirtualMemory
        const auto base_pointer = arg(0), size_pointer = arg(2), flags = arg(3);
        const auto requested = memory_.load<Word>(base_pointer), size = memory_.load<Word>(size_pointer);
        if (arg(1) || !size || size > ram_end || (flags & ~0x3000U) || !(flags & 0x3000U)) break;
        const auto protect = arg(4);
        const auto mode = protect & 0xFF;
        if (!std::has_single_bit(mode) || (protect & ~0x6FFU) || (protect & 0x600) == 0x600 ||
            mode == page_writecopy || mode == page_execute_writecopy)
            return finish(cpu, 5, 0xC0000045); // STATUS_INVALID_PAGE_PROTECTION
        const auto access = mode == page_noaccess ? Memory::inaccessible :
            mode == page_readonly || mode == page_execute || mode == page_execute_read ? Memory::read_only : 0;
        const auto rounded = align_up(size + (requested & (page - 1)), page);
        const auto aligned = requested & ~(page - 1);
        auto base = aligned;
        if (aligned && !(flags & 0x2000)) {
            const auto limit = allocations_.upper_bound(aligned);
            if (limit == allocations_.begin()) return finish(cpu, 5, address_conflict);
            const auto [start, bytes] = *std::prev(limit);
            if (!virtual_allocations_.contains(start) || aligned - start >= bytes || rounded > bytes - (aligned - start))
                return finish(cpu, 5, address_conflict);
            set_page_access(aligned, rounded, access);
        } else {
            base = reserve(aligned, rounded, flags & 0x2000 ? 0x10000 : page);
            if (!base) return finish(cpu, 5, aligned ? address_conflict : no_memory);
            virtual_allocations_.insert(base);
            set_page_access(base, rounded, flags & 0x1000 ? access : Memory::inaccessible);
        }
        memory_.store(base_pointer, base);
        memory_.store(size_pointer, rounded);
        return finish(cpu, 5, 0);
    }
    case 199: { // NtFreeVirtualMemory
        const auto base_pointer = arg(0), size_pointer = arg(1), flags = arg(2);
        const auto base = memory_.load<Word>(base_pointer), size = memory_.load<Word>(size_pointer);
        const auto limit = allocations_.upper_bound(base);
        if (limit == allocations_.begin()) return finish(cpu, 3, bad_parameter);
        const auto allocation = std::prev(limit);
        const auto [start, length] = *allocation;
        if (!virtual_allocations_.contains(start) || base - start >= length || size > length - (base - start))
            return finish(cpu, 3, bad_parameter);
        if (flags == 0x8000 && base == start && !size) {
            set_page_access(start, length, Memory::inaccessible);
            virtual_allocations_.erase(start);
            allocations_.erase(allocation);
            memory_.store<Word>(base_pointer, 0);
            memory_.store<Word>(size_pointer, 0);
        } else if (flags == 0x4000 && (size || base == start)) {
            const auto first = base & ~(page - 1);
            const auto end = size ? align_up(base + size, page) : start + length;
            memory_.store(base_pointer, first);
            memory_.store(size_pointer, end - first);
            std::memset(ram_.data() + (first - guest_base), 0, end - first);
            set_page_access(first, end - first, Memory::inaccessible);
        } else return finish(cpu, 3, bad_parameter);
        return finish(cpu, 3, 0);
    }
    case 291: case 277: case 294: {
        const auto address = arg(0);
        if (ordinal == 291) {
            memory_.fill_elements<Word>(address, 0, 7, false);
            memory_.store<Word>(address, 0x00040001);
            memory_.store(address + 8, address + 8);
            memory_.store(address + 12, address + 8);
            memory_.store<Word>(address + 16, UINT32_MAX);
        } else {
            // The scheduler checks wake predicates before switching current_.
            if (ordinal == 277) wait(cpu, 0, [this, address, waiter = current_->object] {
                const auto owner = memory_.load<Word>(address + 24);
                return !owner || owner == waiter;
            });
            const auto owner = memory_.load<Word>(address + 24);
            const auto recursion = memory_.load<Word>(address + 20);
            const auto lock = memory_.load<Word>(address + 16);
            if (owner && owner != current_->object) break;
            if (ordinal == 277) {
                memory_.store(address + 16, lock + 1);
                memory_.store(address + 20, recursion + 1);
                memory_.store(address + 24, current_->object);
            } else {
                if (!recursion || !owner) break;
                memory_.store(address + 16, lock - 1);
                memory_.store(address + 20, recursion - 1);
                if (recursion == 1) memory_.store<Word>(address + 24, 0);
            }
        }
        return finish(cpu, 1);
    }
    }
    throw KernelStop{ordinal, cpu.eip, std::format("Unbound Xbox kernel operation {} ({})", ordinal, kernel_name(ordinal))};
}

void OfflineBoot::capture_state(const std::filesystem::path& directory) const {
    std::ofstream state(directory / "game-state.json", std::ios::binary | std::ios::noreplace);
    state.exceptions(std::ios::badbit | std::ios::failbit);
    report(state, "captured", {}, threads_.front());
    state.close();
    std::ofstream memory(directory / "guest-memory.bin", std::ios::binary | std::ios::noreplace);
    memory.exceptions(std::ios::badbit | std::ios::failbit);
    memory.write(reinterpret_cast<const char*>(ram_.data()), ram_.size());
    memory.close();
    std::ofstream layout(directory / "guest-memory.json", std::ios::binary | std::ios::noreplace);
    layout.exceptions(std::ios::badbit | std::ios::failbit);
    layout << "{\"base\":" << guest_base << ",\"bytes\":" << ram_.size() << "}\n";
    layout.close();
}

void OfflineBoot::report(std::ostream& output, std::string_view status, std::string_view reason, const Thread& boot_thread) const {
    std::ostringstream out;
    const auto& cpu = *last_cpu_;
    const auto graphics = graphics_.stats();
    const auto render = graphics_.render_stats();
    const bool main_reached = diagnostic_.reached_watch || (status == "breakpoint" && stop_address_ == game_main);
    out << "{\"format\":\"scoobymm-offline-boot-v1\",\"sha256\":" << json(image_.sha256)
        << ",\"entry\":" << json(hex32(image_.entry)) << ",\"status\":" << json(status)
        << ",\"entry_returned\":" << (boot_thread.returned ? "true" : "false")
        << ",\"game_main_reached\":" << (main_reached ? "true" : "false")
        << ",\"checkpoints\":" << checkpoints() << ",\"eip\":" << json(hex32(stop_address_.value_or(cpu.eip)))
        << ",\"reason\":" << json(reason);
    if (failure_ordinal_) {
        out << ",\"kernel_ordinal\":" << *failure_ordinal_ << ",\"kernel_name\":" << json(kernel_name(*failure_ordinal_));
    }
    if (device_stop_) {
        out << ",\"device_access\":{\"address\":" << json(hex32(device_stop_->address))
            << ",\"width_bytes\":" << device_stop_->width << ",\"write\":" << (device_stop_->write ? "true" : "false") << '}';
    }
    // A stopped guest can leave the instruction or stack pointer on an inaccessible page.
    const auto inspect = [&](Word address, std::size_t size) -> Bytes {
        try { return {static_cast<const std::byte*>(memory_.read_access(address, size)), size}; }
        catch (const std::runtime_error&) { return {}; }
    };
    const auto stop = stop_address_.value_or(cpu.eip);
    if (status == "native_boundary" && stop >= guest_base && stop <= ram_end - 16) {
        const auto bytes = inspect(stop, 16);
        out << ",\"target_bytes\":" << (bytes.empty() ? "null" : json(hex_bytes(bytes)));
    }
    out << ",\"disc_mounted\":" << (disc_ ? "true" : "false")
        << ",\"save_failures\":" << storage_failures_
        << ",\"start_presses\":" << start_presses_
        << ",\"confirm_presses\":" << confirm_presses_
        << ",\"b_presses\":" << b_presses_
        << ",\"audio\":{\"initialized\":" << (audio_.ready() ? "true" : "false")
        << ",\"host_output\":" << (audio_.output_ready() ? "true" : "false")
        << ",\"host_peak\":" << audio_.output_peak()
        << ",\"mixed_frames\":" << audio_.frames() << ",\"play_calls\":" << audio_.plays()
        << ",\"stream_packets\":" << audio_.stream_packets() << ",\"stream_completions\":" << audio_.stream_completions()
        << ",\"effects_loaded\":" << audio_.effect_count()
        << ",\"startup_effect_blocks\":" << audio_.startup_effect_blocks()
        << ",\"gameplay_effect_blocks\":" << audio_.gameplay_effect_blocks()
        << ",\"prepared_effect_installs\":" << audio_.prepared_effect_installs()
        << ",\"offline_peak\":" << audio_.peak()
        << ",\"offline_peak_since_effect_load\":" << audio_.peak_since_effect_load();
    if (const auto peak = audio_.peak_since_capture()) out << ",\"offline_peak_since_capture\":" << *peak;
    if (const auto block = audio_.first_invalid_adpcm_block()) {
        out << ",\"first_invalid_adpcm_block\":{\"voice\":" << block->voice
            << ",\"source_address\":" << json(hex32(block->source_address)) << ",\"offset\":" << block->offset
            << ",\"header\":" << json(hex_bytes(std::span(block->header).first(block->channels * 4))) << '}';
    }
    out << "},\"graphics\":{\"initialized\":" << (graphics_.ready() ? "true" : "false")
        << ",\"shader_compilations\":" << render.shader_compilations << ",\"general_vertex_programs\":" << render.general_programs
        << ",\"submissions\":" << graphics.submissions << ",\"draws\":" << graphics.draws
        << ",\"flips\":" << graphics.flips << ",\"clears\":" << graphics.clears
        << ",\"blits\":" << graphics.blits << ",\"overlay_frames\":" << graphics_.overlay_frames()
        << ",\"scanouts\":" << graphics_.scanouts() << ",\"presentations\":" << graphics_.presentations()
        << ",\"captured\":" << (graphics_.captured() ? "true" : "false")
        << ",\"hud\":{\"requests\":" << render.hud_requests << ",\"network\":" << render.hud_network
        << ",\"filtered\":" << render.hud_filtered << ",\"queued\":" << render.hud_queued << ",\"bytes\":" << render.hud_bytes
        << ",\"disk_loads\":" << render.hud_disk_loads << ",\"disk_saves\":" << render.hud_disk_saves << "}}"
        << ",\"last_kernel_site\":" << json(hex32(last_service_site_))
        << ",\"last_kernel_return\":" << json(hex32(last_service_return_)) << ",\"registers\":[";
    for (unsigned i = 0; i < cpu.registers.size(); ++i) {
        if (i) out << ',';
        out << json(hex32(cpu.registers[i]));
    }
    out << "],\"stack_words\":[";
    const auto stack = cpu.registers[esp];
    if (status != "returned" && stack >= guest_base && stack < ram_end) {
        const auto words = std::min<Word>(16, (ram_end - stack) / sizeof(Word));
        for (Word i = 0; i < words; ++i) {
            const auto bytes = inspect(stack + i * sizeof(Word), sizeof(Word));
            if (bytes.empty()) break;
            if (i) out << ',';
            out << json(hex32(u32(bytes, 0)));
        }
    }
    out << "],\"logic_modules\":[";
    bool first_module = true;
    for (const auto& instance : modules_) {
        if (!std::exchange(first_module, false)) out << ',';
        out << "{\"name\":" << json(instance.module->name) << ",\"base\":" << json(hex32(instance.base))
            << ",\"compiled_index\":" << (instance.module - compiled_modules.data()) << '}';
    }
    out << "],\"last_io_path\":" << json(last_io_path_) << ",\"threads\":[";
    for (const auto& thread : threads_) {
        if (thread.id != threads_.front().id) out << ',';
        out << "{\"id\":" << thread.id << ",\"start\":" << json(hex32(thread.routine))
            << ",\"state\":" << json(thread.exited ? "exited" : thread.suspended ? "suspended" : thread.wake ? "waiting" : "ready")
            << ",\"exit_status\":" << thread.exit_status << '}';
    }
    out << "],\"services\":[";
    bool first = true;
    for (unsigned i = 1; i < service_calls_.size(); ++i) if (service_calls_[i]) {
        if (!std::exchange(first, false)) out << ',';
        out << "{\"ordinal\":" << i << ",\"name\":" << json(kernel_name(i)) << ",\"calls\":" << service_calls_[i] << '}';
    }
    out << "],\"io\":[";
    first = true;
    for (const auto& entry : io_) {
        if (!std::exchange(first, false)) out << ',';
        out << "{\"site\":" << json(hex32(entry.site)) << ",\"ordinal\":" << entry.ordinal
            << ",\"status\":" << json(hex32(entry.status)) << ",\"detail\":" << entry.detail
            << ",\"information\":" << entry.information << ",\"path\":" << json(entry.path);
        if (entry.file_offset) out << ",\"file_offset\":" << *entry.file_offset;
        out << '}';
    }
    out << "],\"history\":[";
    const auto count = std::min<std::uint64_t>(diagnostic_.visits, diagnostic_.history.size());
    for (auto i = diagnostic_.visits - count; i < diagnostic_.visits; ++i) {
        if (i != diagnostic_.visits - count) out << ',';
        out << json(hex32(diagnostic_.history[i % diagnostic_.history.size()]));
    }
    out << ']';
    if (diagnostics_ && status != "captured") diagnostics_->report(out);
    output << out.str() << "}\n";
}
}

std::vector<VertexProgram> material_shader_programs(const std::filesystem::path& executable) {
    Xbe image(executable);
    OfflineBoot boot(image, nullptr, 1000000, game_main, false, {}, 1, {});
    return boot.material_programs();
}

std::uint32_t xbox_language(std::string_view code) {
    // The XGetLanguage switch at 0x11480 indexes the title's EN/DE/FR strings.
    if (code == "en") return 1;
    if (code == "de") return 3;
    if (code == "fr") return 4;
    throw std::invalid_argument("Supported languages are en, fr and de");
}
int play_game(PlayOptions& options, std::ostream& report) {
    PlayWindow window(options);
    if (options.launcher && !window.launcher()) {
        report << "{\"status\":\"closed\"}\n";
        return 0;
    }
    Xbe image(options.xbe);
    Disc disc(options.disc);
    if (disc.executable_sha256() != image.sha256) throw std::runtime_error("XISO executable differs from the verified XBE");
    return OfflineBoot(image, &disc, UINT64_MAX, 0, true, options.capture, options.capture_index,
                       options.input, &window, options.frames, options.storage, &options.diagnostics, options.language).run(report);
}

int boot_command(int argc, char* argv[]) {
    try {
        if (argc < 4) throw std::runtime_error("Usage: native-recompiler boot DEFAULT.xbe CHECKPOINT_BUDGET [STOP_ADDRESS] [--disc XISO] [--language en|fr|de] [--audio] [--frame PNG] [--frame-index N] [--start-at-scanout N] [--shader-cache DIR]");
        const auto budget = analysis_map::number(argv[3]);
        int next = 4;
        const auto breakpoint = argc > next && !std::string_view(argv[next]).starts_with("--") ?
            analysis_map::number(argv[next++]) : 0U;
        if (!budget || budget > 200000000) throw std::runtime_error("Boot checkpoint budget must be 1..200000000");
        Xbe image(argv[2]);
        std::optional<Disc> disc;
        bool audio_output = false;
        std::optional<Word> language;
        std::filesystem::path capture;
        std::filesystem::path shader_cache;
        InputScript input;
        Word capture_index = 0;
        while (next < argc) {
            const std::string_view option = argv[next++];
            if (option == "--disc" && !disc && next < argc) {
                disc.emplace(argv[next++]);
                if (disc->executable_sha256() != image.sha256) throw std::runtime_error("XISO executable differs from the verified XBE");
            } else if (option == "--language" && !language && next < argc) {
                language = xbox_language(argv[next++]);
            } else if (option == "--audio" && !audio_output) {
                audio_output = true;
            } else if (option == "--frame" && capture.empty() && next < argc) {
                capture = argv[next++];
                if (capture.extension() != ".png" || std::filesystem::exists(capture)) {
                    throw std::runtime_error("Frame output must be a new PNG file");
                }
            } else if (option == "--frame-index" && !capture_index && next < argc) {
                capture_index = analysis_map::number(argv[next++]);
                if (!capture_index) throw std::runtime_error("Frame index must be at least one");
            } else if (option == "--start-at-scanout" && next < argc) {
                const auto scanout = analysis_map::number(argv[next++]);
                if (!scanout || input.start.size() == 32)
                    throw std::runtime_error("Specify at most 32 nonzero Start scanout indices");
                input.start.push_back(scanout);
            } else if (option == "--shader-cache" && shader_cache.empty() && next < argc) {
                shader_cache = argv[next++];
            } else {
                throw std::runtime_error("Invalid or duplicate boot option: " + std::string(option));
            }
        }
        if (capture_index && capture.empty()) throw std::runtime_error("Frame index requires --frame");
        use_shader_cache(std::move(shader_cache));
        return OfflineBoot(image, disc ? &*disc : nullptr, budget, breakpoint, audio_output,
                           std::move(capture), capture_index ? capture_index : 1, std::move(input), nullptr,0,{},nullptr,language.value_or(1)).run();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
}
