#pragma once
#include "cpu.h"

namespace xbox_native {
// The flame emits every 60 ms. At 30 Hz each newborn has already advanced one
// tick before its first draw. Sampling younger particles changes the flicker.
// The manager visits the flame and halo separately within the same engine frame.
class CandleTiming {
public:
    bool update(Cpu& cpu, Memory& memory, bool original_rate) {
        if (original_rate) {
            engine_ = 0;
            return false;
        }
        const auto type = cpu.registers[ecx];
        const std::string_view field(static_cast<const char*>(memory.read_access(type + 0xD4, 32)), 32);
        const auto name = field.substr(0, field.find('\0'));
        if (name != "Candle_Flamme" && name != "Candle_Halo") return false;

        const auto engine = memory.load<std::uint32_t>(0x01EED350);
        if (!engine) return false;
        const auto frame = memory.load<std::uint32_t>(engine + 0x298);
        const auto stack = cpu.registers[esp];
        const auto elapsed = memory.load<std::uint32_t>(stack + 4);
        const auto seconds = std::bit_cast<float>(elapsed);
        if (!(seconds >= 0.f && seconds <= 0.05f)) {
            engine_ = 0;
            return false;
        }
        if (engine != engine_ || frame != frame_) {
            if (engine != engine_ || frame != frame_ + 1) phase_ = 0;
            engine_ = engine;
            frame_ = frame;
            // The engine caps elapsed time at 50 ms, so at most two ticks are due.
            phase_ += static_cast<double>(seconds) * 30;
            ticks_ = static_cast<unsigned>(phase_);
            phase_ -= ticks_;
        }
        const auto caller = memory.load<std::uint32_t>(stack);
        if (!ticks_) {
            cpu.eip = caller;
            cpu.registers[esp] = stack + 8; // The original function returns with RET 4.
            return true;
        }
        for (unsigned tick = 0; tick < ticks_; ++tick) {
            cpu.registers[ecx] = type;
            cpu.registers[esp] = stack;
            memory.store(stack + 4, std::bit_cast<std::uint32_t>(1.f / 30.f));
            invoke_native(cpu, memory, 0x0002BCF0);
            if (cpu.eip != caller || cpu.registers[esp] != stack + 8)
                throw NativeBoundary(cpu.eip, "Unexpected return from candle particle update");
        }
        memory.store(stack + 4, elapsed);
        return true;
    }
private:
    std::uint32_t engine_{}, frame_{};
    double phase_{};
    unsigned ticks_{};
};

// Some object callbacks count their updates, such as a zombie's turn of 30 to
// 120 steps of one degree. They run only on updates that hold an original 30 Hz
// frame, so their counters, end tests and random choices keep the Xbox pace.
class FrameCadence {
public:
    bool due(const Memory& memory, bool original_rate) {
        const auto engine = memory.load<std::uint32_t>(0x01EED350);
        if (original_rate || !engine) {
            engine_ = 0;
            return true;
        }
        const auto frame = memory.load<std::uint32_t>(engine + 0x298);
        if (engine != engine_ || frame != frame_) {
            // Callbacks can skip updates, such as a rock that counts only while a
            // hero touches it, so the phase carries over a gap.
            if (engine != engine_) phase_ = 0;
            engine_ = engine;
            frame_ = frame;
            // 0x1855F stores the elapsed seconds of this update, at most 50 ms.
            // An update longer than a frame still runs the callback once.
            phase_ += static_cast<double>(std::bit_cast<float>(memory.load<std::uint32_t>(engine + 0x290))) * 30;
            due_ = phase_ >= 1;
            phase_ -= static_cast<unsigned>(phase_);
        }
        return due_;
    }
private:
    std::uint32_t engine_{}, frame_{};
    double phase_{};
    bool due_ = true;
};
}
