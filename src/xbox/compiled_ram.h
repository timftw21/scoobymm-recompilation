#pragma once
#include "cpu.h"
#include <algorithm>
#include <memory>

namespace xbox_native {

// Compiled guest code runs on the scheduler's thread, including when it
// switches guest fibers. Keep one translation per writable 4 KiB page.
// Read-only pages, MMIO, unmapped and split accesses go through Memory.
class CompiledRam {
    static constexpr std::size_t page_size = 4096;
    static constexpr std::size_t page_count = (1ULL << 32) / page_size;
    using Bias = std::uintptr_t;
    static inline thread_local const CompiledRam* current_ = nullptr;
    static inline Bias empty_[page_count]{};
    Memory& bus_;
    std::unique_ptr<Bias[]> pages_ = std::make_unique<Bias[]>(page_count);

public:
    explicit CompiledRam(Memory& bus) : bus_(bus) {}

    void map(std::uint32_t address, std::span<std::byte> bytes, bool writable) {
        if ((address | bytes.size()) % page_size || bytes.size() > (1ULL << 32) - address)
            throw std::runtime_error("Invalid compiled RAM page range");
        const auto bias = writable ? reinterpret_cast<Bias>(bytes.data()) - address : 0;
        std::fill_n(pages_.get() + address / page_size, bytes.size() / page_size, bias);
    }

    struct Scope {
        explicit Scope(const CompiledRam& ram) : previous(current_) { current_ = &ram; }
        ~Scope() { current_ = previous; }
        Scope(const Scope&) = delete;
        const CompiledRam* previous;
    };

    class Access {
        Memory& bus_;
        const Bias* pages_;
        Bias lookup(std::uint32_t address, unsigned size) const {
            const auto bias = pages_[address >> 12];
            return size && size <= page_size - (address & 4095) ? bias : 0;
        }
        // Keep the less common paths out of the instruction stream.
        template<class T> [[gnu::noinline]] T read(std::uint32_t address) const { return bus_.load<T>(address); }
        template<class T> [[gnu::noinline]] void write(std::uint32_t address, T value) const { bus_.store(address, value); }
        [[gnu::noinline]] void* writable(std::uint32_t address, unsigned size) const { return bus_.access(address,size); }
        [[gnu::noinline]] const void* readable(std::uint32_t address, unsigned size) const { return bus_.read_access(address,size); }

    public:
        explicit Access(Memory& bus) : bus_(bus) {
            pages_ = current_ && &current_->bus_ == &bus ? current_->pages_.get() : empty_;
        }
        std::byte* window(std::uint32_t address,unsigned size) const {
            const auto bias = lookup(address,size);
            return bias ? reinterpret_cast<std::byte*>(bias + address) : nullptr;
        }
        template<class T> T load(std::uint32_t address) const {
            static_assert(std::is_unsigned_v<T> && sizeof(T) <= 8);
            const auto bias = lookup(address,sizeof(T));
            if (!bias) [[unlikely]] return read<T>(address);
            T value;
            std::memcpy(&value,reinterpret_cast<const void*>(bias + address),sizeof(value));
            if constexpr (std::endian::native == std::endian::big) value = std::byteswap(value);
            return value;
        }
        template<class T> void store(std::uint32_t address,T value) const {
            static_assert(std::is_unsigned_v<T> && sizeof(T) <= 8);
            const auto bias = lookup(address,sizeof(T));
            if (!bias) [[unlikely]] return write(address,value);
            if constexpr (std::endian::native == std::endian::big) value = std::byteswap(value);
            std::memcpy(reinterpret_cast<void*>(bias + address),&value,sizeof(value));
        }
        void* access(std::uint32_t address,unsigned size) const {
            if (const auto bias = lookup(address,size)) [[likely]] return reinterpret_cast<void*>(bias + address);
            return writable(address,size);
        }
        const void* read_access(std::uint32_t address,unsigned size) const {
            if (const auto bias = lookup(address,size)) [[likely]] return reinterpret_cast<const void*>(bias + address);
            return readable(address,size);
        }
    };

    // Share scalar page checks across the many disc routines. Keep the same
    // checks inline in the executable's engine loops.
    class ModuleAccess : public Access {
    public:
        using Access::Access;
        template<class T> [[gnu::noinline]] T load(std::uint32_t address) const {
            return Access::load<T>(address);
        }
        template<class T> [[gnu::noinline]] void store(std::uint32_t address, T value) const {
            Access::store(address, value);
        }
    };
};
}
