#pragma once
#include "file.h"

// Payloads linked into the Linux program by resources/embedded.S.in. Windows
// keeps them as resources of scoobymm.exe (resources/scoobymm.rc).
extern "C" {
extern const std::byte scoobymm_shader_bank[], scoobymm_shader_bank_end[];
extern const std::byte scoobymm_upscaler_model[], scoobymm_upscaler_model_end[];
extern const std::byte scoobymm_icon[], scoobymm_icon_end[];
}
namespace xbox_native {
// The PNG of resources/scoobymm.png, which Windows takes from the executable's icon.
Bytes application_icon();
}
