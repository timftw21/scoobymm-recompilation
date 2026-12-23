#pragma once

#include "xbe.h"
#include <Zydis/Zydis.h>
#include <array>
#include <map>

namespace xbox_native {

// How an operand authored per 30 Hz update follows the elapsed time: an amount
// that is added, the bound of a squared amount, the factor of a value that is
// kept, or the share of a remaining difference that is taken.
enum class FrameOperand : std::uint8_t { step, square, keep, approach };

struct Instruction {
    std::uint32_t address{};
    ZydisDecodedInstruction decoded{};
    std::array<ZydisDecodedOperand, ZYDIS_MAX_OPERAND_COUNT> operands{};
    std::array<std::byte, ZYDIS_MAX_INSTRUCTION_LENGTH> bytes{};
    std::string text;
    std::optional<std::uint32_t> kernel_ordinal;
    std::optional<std::uint32_t> checked_target;
    std::vector<std::pair<std::uint32_t,std::uint32_t>> caller_targets;
    std::vector<std::uint32_t> jump_targets;
    std::vector<std::uint32_t> external_jump_targets;
    // Evidence-bound destinations of an indirect CALL or JMP, sorted.
    std::vector<std::uint32_t> allowed_targets;
    bool reject_transfer{}; // No original value can reach this indirect transfer.
    bool address_taken_bound{}; // Any XBE routine whose address the image contains, or a module routine.
    bool cross_function_branch{};
    bool missing_target{};
    bool missing_fallthrough{};
    bool cross_function_fallthrough{};
    bool relocated_displacement{}, relocated_immediate{}, call_next_instruction{};
    bool frame_step_operand{}; // A verified x87 input authored per 30 Hz update.
    FrameOperand frame_operand{};
    std::optional<std::uint32_t> frame_exit; // Continues here while no original 30 Hz update is due.
    bool saves_jump{}, resumes_jump{};
    std::optional<std::uint32_t> target() const;
};

struct Function {
    std::uint32_t entry{};
    std::map<std::uint32_t, Instruction> instructions;
    std::vector<std::uint32_t> loop_headers;
    std::vector<std::uint32_t> alternate_entries;
    bool platform_binding{};
    std::vector<std::uint32_t> platform_alternates;
    bool relocatable{};

    // Disc routines can occur at different offsets in different modules.
    // All guest PCs in their generated code are relative to the entry EIP.
    std::uint32_t offset(std::uint32_t pc) const { return relocatable ? pc - entry : pc; }
};

struct LoweringIssue {
    std::uint32_t address;
    std::string bytes, instruction, reason;
};

// A routine that runs encoded x87, MMX or SSE instructions the host compiler
// cannot express. Its pointer arguments arrive in rcx and rdx under the Windows
// x64 convention and in rdi and rsi under System V.
struct NativeHelper {
    std::vector<std::uint8_t> bytes;
    std::vector<std::string> before, after; // Intel-syntax instructions around the encoded bytes.
    unsigned pointers{};
    bool operator==(const NativeHelper&) const = default;
};
std::string masm_helper(const std::string& name, const NativeHelper&);
std::string gas_helper(const std::string& name, const NativeHelper&);

struct LoweredFunction {
    std::string source;
    std::vector<LoweringIssue> issues;
    std::map<std::string, NativeHelper> native_helpers;
    bool floating{};
};

LoweredFunction lower(const Function& function, const std::map<std::uint32_t, std::string>& module_symbols = {});
std::string lower_float_block(const Function&, std::uint32_t header, std::uint32_t* fallthrough = nullptr);

} // namespace xbox_native
