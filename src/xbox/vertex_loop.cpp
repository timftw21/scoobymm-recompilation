#include "lower.h"
#include <algorithm>
#include <format>
#include <sstream>

namespace xbox_native {
namespace {
struct Window {
    std::int64_t first = INT64_MAX, end = INT64_MIN;
    bool written = false;
};
struct Access {
    ZydisRegister base;
    std::int64_t offset;
    ZydisRegister segment;
};
bool gpr(const ZydisDecodedOperand& operand) {
    return operand.type == ZYDIS_OPERAND_TYPE_REGISTER && operand.size == 32 &&
           operand.reg.value >= ZYDIS_REGISTER_EAX && operand.reg.value <= ZYDIS_REGISTER_EDI;
}
std::string window_name(ZydisRegister base) {
    return std::string("ram_") + ZydisRegisterGetString(base);
}
}

// Validate the spans used by a transform loop or a straight run of x87
// operations once. Keep every label and the ordinary instruction path for
// branches into the run, device memory, faults and unmasked FP exceptions.
std::string lower_float_block(const Function& function, std::uint32_t header, std::uint32_t* fallthrough) {
    std::map<ZydisRegister,std::optional<std::int64_t>> offsets;
    std::map<ZydisRegister,Window> windows;
    std::map<std::uint32_t,Access> accesses;
    std::vector<const Instruction*> body;
    const Instruction* last_fp = nullptr;
    const Instruction* last_fp_memory = nullptr;
    unsigned fp_count = 0;
    bool closed = false;
    auto next = header;
    auto it = function.instructions.find(header);
    for (; it != function.instructions.end() && body.size() < 96; ++it) {
        const auto& [address, op] = *it;
        const auto& ins = op.decoded;
        const auto& a = op.operands[0];
        const auto& b = op.operands[1];
        if (address != next || op.missing_fallthrough || op.cross_function_fallthrough ||
            op.relocated_displacement || op.relocated_immediate || op.frame_step_operand || op.frame_exit ||
            // Preserve stream, camera and HUD callbacks from the ordinary lowering.
            (!function.relocatable && (address == 0x29445 || address == 0x29473 || address == 0x464D3 ||
                address == 0x48300 || address == 0x770CA || address == 0x4A733)) ||
            (address != header && std::ranges::find(function.loop_headers,address) != function.loop_headers.end()))
            break;
        if (!fallthrough && ins.mnemonic == ZYDIS_MNEMONIC_JNZ && op.target() == header &&
            !op.missing_target && !op.cross_function_branch) { closed = true; next += ins.length; break; }
        if (ins.attributes & (ZYDIS_ATTRIB_HAS_LOCK | ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE | ZYDIS_ATTRIB_HAS_REPNE))
            break;
        const bool move = ins.mnemonic == ZYDIS_MNEMONIC_MOV;
        const bool add = ins.mnemonic == ZYDIS_MNEMONIC_ADD, dec = ins.mnemonic == ZYDIS_MNEMONIC_DEC;
        const bool fp = ins.mnemonic == ZYDIS_MNEMONIC_FLD || ins.mnemonic == ZYDIS_MNEMONIC_FSTP ||
                        ins.mnemonic == ZYDIS_MNEMONIC_FADD || ins.mnemonic == ZYDIS_MNEMONIC_FMUL ||
                        ins.mnemonic == ZYDIS_MNEMONIC_FXCH ||
                        (fallthrough && (ins.mnemonic == ZYDIS_MNEMONIC_FST || ins.mnemonic == ZYDIS_MNEMONIC_FSUB ||
                          ins.mnemonic == ZYDIS_MNEMONIC_FADDP || ins.mnemonic == ZYDIS_MNEMONIC_FMULP ||
                          ins.mnemonic == ZYDIS_MNEMONIC_FSUBP || ins.mnemonic == ZYDIS_MNEMONIC_FDIVP ||
                          ins.mnemonic == ZYDIS_MNEMONIC_FCOM || ins.mnemonic == ZYDIS_MNEMONIC_FCOMP ||
                          ins.mnemonic == ZYDIS_MNEMONIC_FCOMPP || ins.mnemonic == ZYDIS_MNEMONIC_FCHS));
        if (move) {
            if (!((gpr(a) && b.type == ZYDIS_OPERAND_TYPE_MEMORY && b.size == 32) ||
                  (gpr(b) && a.type == ZYDIS_OPERAND_TYPE_MEMORY && a.size == 32))) break;
        } else if (add || dec) {
            if (!gpr(a) || (add && b.type != ZYDIS_OPERAND_TYPE_IMMEDIATE)) break;
        } else if (!fp) break;
        const auto operands=std::span(op.operands).first(ins.operand_count_visible);
        const auto memory=std::ranges::find(operands,ZYDIS_OPERAND_TYPE_MEMORY,&ZydisDecodedOperand::type);
        if (memory!=operands.end()) {
            const auto& operand=*memory;
            const auto& mem = operand.mem;
            if (operand.size != 32 || mem.type != ZYDIS_MEMOP_TYPE_MEM || mem.index != ZYDIS_REGISTER_NONE ||
                (mem.segment != ZYDIS_REGISTER_DS && mem.segment != ZYDIS_REGISTER_SS) ||
                mem.base < ZYDIS_REGISTER_EAX || mem.base > ZYDIS_REGISTER_EDI || ins.address_width != 32)
                break;
            // These loads invoke the camera binding in the ordinary lowering.
            if (!function.relocatable && (address == 0xA29F4 || address == 0xA29FA || address == 0xA29FD)) break;
            auto& delta = offsets.try_emplace(mem.base,0).first->second;
            if (!delta) break;
            const std::int64_t offset = *delta + (mem.disp.has_displacement ? mem.disp.value : 0);
            if (offset < INT32_MIN || offset > INT32_MAX) break;
            auto& range = windows[mem.base];
            range.written |= (operand.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0;
            range.first = std::min(range.first,offset);
            range.end = std::max(range.end,offset+4);
            if (range.end-range.first > 4096) return {};
            accesses.emplace(address,Access{mem.base,offset,mem.segment});
            if (fp) last_fp_memory = &op;
        }
        if (fp) { last_fp = &op; ++fp_count; }
        next += ins.length;
        if (move && gpr(a)) offsets[a.reg.value].reset();
        if (add || dec) {
            auto& delta = offsets.try_emplace(a.reg.value,0).first->second;
            if (delta) *delta += dec ? -1LL : static_cast<std::int32_t>(b.imm.value.u);
        }
        body.push_back(&op);
    }
    if ((!closed && !fallthrough) || fp_count < 8 || !last_fp_memory || windows.size() > 4 ||
        !function.instructions.contains(next)) return {};
    if (fallthrough) *fallthrough = next;

    std::ostringstream out;
    out << "#if defined(__clang__) && defined(__x86_64__)\n    {\n"
           "    std::uint16_t control; asm volatile(\"fnstcw %0\" : \"=m\"(control));\n"
           "    if ((control & 63) == 63) {\n";
    for (const auto& [base,range] : windows)
        out << std::format("    const auto {0}_address = {1} + 0x{2:08X}U;\n    {3}std::byte* {0};\n",
                           window_name(base),ZydisRegisterGetString(base),static_cast<std::uint32_t>(range.first),range.written ? "" : "const ");
    if (!function.relocatable) {
        out << "    if (true";
        for (const auto& [base,range] : windows)
            out << std::format(" && ({0}=ram.window({0}_address,{1}))",window_name(base),range.end-range.first);
        out << ") {\n";
    } else {
        out << "    const bool mapped = [&] { try {\n";
        for (const auto& [base,range] : windows)
            out << std::format("        {0} = static_cast<{2}std::byte*>(memory.{3}({0}_address,{1}));\n",
                               window_name(base),range.end-range.first,range.written ? "" : "const ",range.written ? "access" : "read_access");
        out << "        return true;\n    } catch (const std::runtime_error&) { return false; } }();\n    if (mapped) {\n";
    }
    for (const auto* op : body) {
        const auto& ins = op->decoded;
        const auto& a = op->operands[0];
        const auto& b = op->operands[1];
        const auto access = accesses.find(op->address);
        std::string pointer;
        if (access != accesses.end()) {
            const auto& [base,offset,segment] = access->second;
            pointer = std::format("{} + {}",window_name(base),offset-windows.at(base).first);
        }
        if (ins.mnemonic == ZYDIS_MNEMONIC_MOV) {
            if (gpr(a)) out << std::format("        std::memcpy(&{}, {}, 4);\n",ZydisRegisterGetString(a.reg.value),pointer);
            else out << std::format("        std::memcpy({}, &{}, 4);\n",pointer,ZydisRegisterGetString(b.reg.value));
        } else if (ins.mnemonic == ZYDIS_MNEMONIC_ADD) {
            out << std::format("        flags=add_flags<32>(flags,{0},{1}U); {0}+={1}U;\n",
                               ZydisRegisterGetString(a.reg.value),static_cast<std::uint32_t>(b.imm.value.u));
        } else if (ins.mnemonic == ZYDIS_MNEMONIC_DEC) {
            out << std::format("        flags=(sub_flags<32>(flags,{0},1U)&~carry)|(flags&carry); --{0};\n",
                               ZydisRegisterGetString(a.reg.value));
        } else if (!pointer.empty()) {
            const auto mnemonic = ZydisMnemonicGetString(ins.mnemonic);
            const bool store=ins.mnemonic == ZYDIS_MNEMONIC_FSTP || ins.mnemonic == ZYDIS_MNEMONIC_FST;
            const auto constraint = store ? "\"+m\"" : ": \"m\"";
            out << std::format("        asm volatile(\"{}s %0\" : {}(*reinterpret_cast<{}std::byte(*)[4]>({})));\n",
                               mnemonic,constraint,store ? "" : "const ",pointer);
        } else {
            const auto modrm = 0xC0 | (ins.raw.modrm.reg<<3) | ins.raw.modrm.rm;
            out << std::format("        asm volatile(\".byte 0x{:02X},0x{:02X}\" : : );\n",ins.opcode,modrm);
        }
    }
    const auto& fp = last_fp->decoded;
    const auto opcode = ((fp.opcode & 7U)<<8) | (fp.raw.modrm.mod<<6) | (fp.raw.modrm.reg<<3) | fp.raw.modrm.rm;
    const auto& data = accesses.at(last_fp_memory->address);
    out << std::format("        cpu.floating.instruction={}0x{:08X}U; cpu.floating.opcode={};\n",
                       function.relocatable ? "code_base + " : "",function.offset(last_fp->address),opcode)
        << std::format("        cpu.floating.data={}_address+{}U; cpu.floating.data_selector=cpu.{}_selector;\n",
                       window_name(data.base),data.offset-windows.at(data.base).first,data.segment == ZYDIS_REGISTER_SS ? "ss" : "ds")
        << "        cpu.floating.code_selector=cpu.cs_selector;\n";
    if (closed) out << std::format("        if (!(flags & zero)) goto i_{:08X};\n",function.offset(header));
    out << std::format("        goto i_{:08X};\n",function.offset(next))
        << "    }\n    }\n    }\n#endif\n";
    return out.str();
}
}
