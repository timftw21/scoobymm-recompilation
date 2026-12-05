#include "shaders.h"
#include "upscaler_model.h"
#ifdef _WIN32
#include <Windows.h>
#else
#include "embedded.h"
#endif
#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace xbox_native {
namespace {
constexpr auto kinds = static_cast<unsigned>(ShaderKind::count);
constexpr auto header_size = (kinds + 1) * sizeof(std::uint32_t);

// Windows embeds each payload as a resource (resources/scoobymm.rc); Linux
// links it as a section (resources/embedded.S.in).
#ifdef _WIN32
Bytes resource_bytes(const wchar_t* name, const char* missing) {
    const auto resource = FindResourceW(nullptr, name, MAKEINTRESOURCEW(10));
    if (!resource) throw std::runtime_error(missing);
    const auto* data = static_cast<const std::byte*>(LockResource(LoadResource(nullptr, resource)));
    if (!data) throw std::runtime_error(missing);
    return {data, SizeofResource(nullptr, resource)};
}
#endif

Bytes bank() {
    static const auto bytes = []() -> Bytes {
#ifdef _WIN32
        const auto bank = resource_bytes(L"SCOOBYMM_SHADERS", "Missing embedded shader bank");
#else
        const Bytes bank{scoobymm_shader_bank, std::size_t(scoobymm_shader_bank_end - scoobymm_shader_bank)};
#endif
        if (bank.size() < header_size) throw std::runtime_error("Invalid embedded shader bank");
        return bank;
    }();
    return bytes;
}
}

std::span<const StaticVertex> static_vertex_shaders() {
    static const auto materials = [] {
        std::vector<StaticVertex> result;
        const auto bytes = bank();
        std::size_t offset = u32(bytes, kinds * 4);
        if (offset < header_size || offset > bytes.size()) throw std::runtime_error("Invalid material bank offset");
        while (offset < bytes.size()) {
            StaticVertex entry;
            const auto count = u32(bytes, offset), size = u32(bytes, offset + 4);
            offset += 8;
            if (!count || count > entry.program.tokens.size() || count * 16 > bytes.size() - offset)
                throw std::runtime_error("Invalid embedded vertex program");
            std::memcpy(entry.program.tokens.data(), bytes.data() + offset, count * 16);
            offset += count * 16;
            if (size < 32 || size > bytes.size() - offset || u32(bytes, offset) != 0x43425844 || u32(bytes, offset + 24) != size)
                throw std::runtime_error("Invalid embedded material bytecode");
            entry.bytes = bytes.subspan(offset, size);
            offset += size;
            result.push_back(std::move(entry));
        }
        return result;
    }();
    return materials;
}

ShaderBinary shader_binary(ShaderKind kind, const VertexProgram* program) {
    if (kind == ShaderKind::vertex && program) {
        const auto materials = static_vertex_shaders();
        const auto match = std::ranges::lower_bound(materials, *program, {}, &StaticVertex::program);
        if (match != materials.end() && match->program == *program) return {match->bytes};
    }
    const auto index = static_cast<unsigned>(kind);
    const auto bytes = bank();
    if (index >= kinds) throw std::runtime_error("Invalid shader kind");
    const auto first = u32(bytes, index * 4), last = u32(bytes, (index + 1) * 4);
    if (first < header_size || first >= last || last > bytes.size()) throw std::runtime_error("Invalid shader range");
    return {bytes.subspan(first, last - first), false, program != nullptr};
}

// Only offline diagnostics and baking use a writable compiler cache.
void use_shader_cache(std::filesystem::path) {}

Bytes upscaler_checkpoint() {
#ifdef _WIN32
    return resource_bytes(L"SCOOBYMM_UPSCALER", "Missing embedded HUD upscaler model");
#else
    return {scoobymm_upscaler_model, std::size_t(scoobymm_upscaler_model_end - scoobymm_upscaler_model)};
#endif
}
#ifndef _WIN32
Bytes application_icon() { return {scoobymm_icon, std::size_t(scoobymm_icon_end - scoobymm_icon)}; }
#endif
}
