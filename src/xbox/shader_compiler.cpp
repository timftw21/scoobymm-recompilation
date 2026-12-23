#include "shaders.h"
#include "host.h"
#include "upscaler_model.h"
#ifdef _WIN32
#include <Windows.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#else
#include "embedded.h"
#include <vkd3d_shader.h>
#ifndef SCOOBYMM_VKD3D_PATCHES
#define SCOOBYMM_VKD3D_PATCHES "" // Hashes of cmake/vkd3d-*.patch, which the version does not cover.
#endif
#endif
#include <algorithm>
#include <cstring>
#include <format>
#include <map>

namespace xbox_native {
namespace {
std::filesystem::path cache_directory;
constexpr auto max_blob = 2 * 1024 * 1024;
using ShaderOffsets = std::array<std::uint32_t, static_cast<unsigned>(ShaderKind::count) + 1>;

// Names the compiler build, so its cached bytecode is not reused after an update.
std::string compiler_identity() {
#ifdef _WIN32
    const auto* image = reinterpret_cast<const std::byte*>(GetModuleHandleW(D3DCOMPILER_DLL_W));
    if (!image) throw std::runtime_error("The HLSL compiler is not loaded");
    const auto* headers = reinterpret_cast<const IMAGE_NT_HEADERS*>(image + reinterpret_cast<const IMAGE_DOS_HEADER*>(image)->e_lfanew);
    return std::format("d3dcompiler {:08X} {:08X}", headers->FileHeader.TimeDateStamp, headers->OptionalHeader.SizeOfImage);
#else
    return std::format("{} {}", vkd3d_shader_get_version(nullptr, nullptr), SCOOBYMM_VKD3D_PATCHES);
#endif
}

std::filesystem::path cache_file(std::string_view source, const char* profile, bool gui) {
    if (cache_directory.empty()) return {};
    std::string key = gui ? "dxbc-default-v1 " : "dxbc-strict-o3-v1 ";
    key += compiler_identity();
    key += ' ';
    key += profile;
    key += '\n';
    key += source;
    return cache_directory / (sha256(std::as_bytes(std::span(key))) + ".dxbc");
}
}

void use_shader_cache(std::filesystem::path directory) {
    if (!directory.empty()) std::filesystem::create_directories(directory);
    cache_directory = std::move(directory);
}

ShaderBinary shader_binary(ShaderKind kind, const VertexProgram* program) {
    const bool translated = kind == ShaderKind::vertex || kind == ShaderKind::launch;
    if (program && !translated) throw std::runtime_error("Invalid shader program");
    const auto normalized = program ? normalize_vertex_program(*program) : VertexProgram{};
    const auto key = std::pair{kind, normalized};
    // One thread owns rendering. Keep bytecode backing stable for ID3DBlob views.
    static std::map<std::pair<ShaderKind, VertexProgram>, std::vector<std::byte>> cache;
    if (const auto found = cache.find(key); found != cache.end()) return {found->second, false};
    if (cache.size() >= 1024) throw std::runtime_error("Shader bytecode cache is full");
    const auto source = program ? translate_vertex_program(normalized, kind == ShaderKind::launch).source : shader_source(kind);
    const bool gui = kind == ShaderKind::gui_vertex || kind == ShaderKind::gui_pixel;
    const auto path = cache_file(source, shader_profile(kind), gui);
    if (!path.empty() && std::filesystem::exists(path)) {
        File file(path);
        if (file.size() < 32 || file.size() > max_blob) throw std::runtime_error("Invalid cached shader bytecode size");
        auto data = file.read(0, static_cast<std::size_t>(file.size()));
        if (u32(data, 0) != 0x43425844U || u32(data, 24) != data.size()) throw std::runtime_error("Invalid cached DXBC header");
        return {cache.emplace(key, std::move(data)).first->second, false};
    }
#ifdef _WIN32
    Microsoft::WRL::ComPtr<ID3DBlob> code, errors;
    const auto result = D3DCompile(source.data(), source.size(), "Xbox native shader", nullptr, nullptr, "main",
        shader_profile(kind), gui ? 0 : D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
    if (FAILED(result)) {
        throw std::runtime_error(std::format("Shader {} compilation failed: {}", unsigned(kind),
            errors ? static_cast<const char*>(errors->GetBufferPointer()) : "D3DCompile failed"));
    }
    const auto size = code->GetBufferSize();
    const auto* begin = static_cast<const std::byte*>(code->GetBufferPointer());
#else
    // The same HLSL, through vkd3d-shader into Shader Model 4 and 5 bytecode.
    vkd3d_shader_hlsl_source_info hlsl{};
    hlsl.type = VKD3D_SHADER_STRUCTURE_TYPE_HLSL_SOURCE_INFO;
    hlsl.entry_point = "main";
    hlsl.profile = shader_profile(kind);
    const vkd3d_shader_compile_option options[]{{VKD3D_SHADER_COMPILE_OPTION_STRIP_DEBUG, 1}};
    vkd3d_shader_compile_info info{};
    info.type = VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO;
    info.next = &hlsl;
    info.source = {source.data(), source.size()};
    info.source_type = VKD3D_SHADER_SOURCE_HLSL;
    info.target_type = VKD3D_SHADER_TARGET_DXBC_TPF;
    info.options = options;
    info.option_count = 1;
    info.log_level = VKD3D_SHADER_LOG_WARNING;
    info.source_name = "Xbox native shader";
    struct Output {
        vkd3d_shader_code code{};
        char* messages = nullptr;
        ~Output() { vkd3d_shader_free_shader_code(&code); vkd3d_shader_free_messages(messages); }
    } output;
    if (vkd3d_shader_compile(&info, &output.code, &output.messages) < 0) {
        throw std::runtime_error(std::format("Shader {} compilation failed: {}", unsigned(kind),
            output.messages ? output.messages : "vkd3d-shader failed"));
    }
    const auto size = output.code.size;
    const auto* begin = static_cast<const std::byte*>(output.code.code);
#endif
    if (size > max_blob) throw std::runtime_error("Compiled shader exceeds bytecode limit");
    if (!path.empty()) {
        auto temporary = path;
        temporary += std::format(".{}.tmp", host::process_id());
        write_text(temporary, {reinterpret_cast<const char*>(begin), size});
        std::error_code error;
        std::filesystem::rename(temporary, path, error);
        if (error) {
            std::filesystem::remove(temporary);
            if (!std::filesystem::exists(path)) throw std::system_error(error);
        }
    }
    auto [stored, inserted] = cache.emplace(key, std::vector(begin, begin + size));
    return {stored->second, inserted};
}
void bake_shaders(const std::filesystem::path& output, std::span<const VertexProgram> programs) {
    ShaderOffsets offsets{};
    std::vector<std::byte> bank(sizeof(offsets));
    const auto append = [&](Bytes bytes) { bank.insert(bank.end(), bytes.begin(), bytes.end()); };
    for (unsigned i = 0; i < static_cast<unsigned>(ShaderKind::count); ++i) {
        offsets[i] = static_cast<std::uint32_t>(bank.size());
        const auto kind = static_cast<ShaderKind>(i);
        append(shader_binary(kind).bytes);
    }
    offsets.back() = static_cast<std::uint32_t>(bank.size());
    std::memcpy(bank.data(),offsets.data(),sizeof(offsets));
    for (const auto& program : programs) {
        const auto code = shader_binary(ShaderKind::vertex, &program).bytes;
        const auto count = validate_vertex_program(program, false).instructions;
        const std::array header{count, static_cast<std::uint32_t>(code.size())};
        append(std::as_bytes(std::span(header)));
        append(std::as_bytes(std::span(program.tokens).subspan(program.start, count)));
        append(code);
    }
    auto temporary = output;
    temporary += std::format(".{}.tmp",host::process_id());
    write_text(temporary,{reinterpret_cast<const char*>(bank.data()),bank.size()});
    try {
        std::filesystem::rename(temporary,output);
    } catch (...) {
        std::error_code ignored;
        std::filesystem::remove(temporary,ignored);
        throw;
    }
}
std::span<const StaticVertex> static_vertex_shaders() { return {}; }
}
namespace xbox_native {
// The tool reads the checkpoint the game embeds from the source tree.
Bytes upscaler_checkpoint() {
    static const auto bytes = [] {
        File file(SCOOBYMM_UPSCALER_MODEL);
        return file.read(0, static_cast<std::size_t>(file.size()));
    }();
    return bytes;
}
#ifndef _WIN32
// The icon the game links in; the tool's window and renderer read it from the source tree.
Bytes application_icon() {
    static const auto bytes = [] {
        File file(SCOOBYMM_ICON);
        return file.read(0, static_cast<std::size_t>(file.size()));
    }();
    return bytes;
}
#endif
}
