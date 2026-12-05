#include "retroshelf/engine_c_api.h"
#include "retroshelf/bios_image_validator.hpp"

#include "retroshelf/cpu.hpp"
#include "retroshelf/gs_framebuffer.hpp"
#include "retroshelf/ee_gif_gs_runtime.hpp"
#include "retroshelf/ee_gif_dmac.hpp"
#include "retroshelf/ee_vif1.hpp"
#include "retroshelf/ee_vif1_command_decoder.hpp"
#include "retroshelf/ee_vif1_dmac.hpp"
#include "retroshelf/vu1_memory.hpp"
#include "retroshelf/ee_execution_runner.hpp"
#include "retroshelf/gs_gif_pipeline.hpp"
#include "retroshelf/gs_packet_processor.hpp"
#include "retroshelf/iso9660_disc.hpp"
#include "retroshelf/ps2_disc_execution.hpp"
#include "retroshelf/ps2_ee_memory_map.hpp"
#include "retroshelf/ps2_boot_image.hpp"
#include "retroshelf/system_bus.hpp"
#include "retroshelf/ee_interrupt_controller.hpp"
#include "retroshelf/ee_timer.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <string>
#include <vector>

namespace {
retroshelf::GsFramebuffer g_preview_framebuffer;
bool g_preview_ready = false;
std::vector<retroshelf::EeExecutionRunner::TraceEntry> g_last_trace;
std::string g_last_execution_message;

void write_u64_le(std::vector<std::uint8_t>& bytes, std::size_t offset,
                  std::uint64_t value) {
    for (std::size_t i = 0; i < 8; ++i) {
        bytes[offset + i] = static_cast<std::uint8_t>(value >> (i * 8U));
    }
}

// Build a small, synthetic PACKED GIF stream so the native preview exercises
// the same GIF decoder -> GS register state -> primitive renderer path as the
// current pipeline tests. It is still a test pattern, not a PS2 game's output.
std::vector<std::uint8_t> make_preview_gif_stream() {
    constexpr std::size_t tag_bytes = 32;
    constexpr std::size_t tag_count = 5;
    std::vector<std::uint8_t> bytes(tag_bytes * tag_count, 0);
    const std::uint8_t addresses[tag_count] = {0x0, 0x1, 0x5, 0x5, 0x5};
    const auto fixed = [](std::uint64_t pixels) {
        return pixels << 4U; // GS XYZ coordinates are 12.4 fixed-point here.
    };
    const std::uint64_t values[tag_count] = {
        0x3ULL,                    // PRIM: triangle list
        0xFFFFDC00ULL,             // RGBAQ: opaque cyan in this register model
        (fixed(28) << 16U) | fixed(160),
        (fixed(202) << 16U) | fixed(38),
        (fixed(202) << 16U) | fixed(282)
    };

    for (std::size_t i = 0; i < tag_count; ++i) {
        const bool last = i + 1U == tag_count;
        // NLOOP=1, EOP on the final tag, FLG=PACKED, NREG=1.
        const std::uint64_t tag = 1ULL | (last ? (1ULL << 15U) : 0ULL) |
                                  (1ULL << 60U);
        const std::size_t offset = i * tag_bytes;
        write_u64_le(bytes, offset, tag);
        write_u64_le(bytes, offset + 8U, addresses[i]);
        write_u64_le(bytes, offset + 16U, values[i]);
        write_u64_le(bytes, offset + 24U, 0ULL);
    }
    return bytes;
}
} // namespace

extern "C" int32_t retroshelf_engine_render_demo_frame(void) {
    constexpr std::size_t width = 320;
    constexpr std::size_t height = 240;
    if (!g_preview_framebuffer.resize(width, height)) {
        g_preview_ready = false;
        return 0;
    }
    // Keep the preview synthetic, but route its GIF stream through the same
    // EE GIF DMA -> packet parser -> GS pipeline runtime used by integration
    // tests. This is still not output from a running PS2 game.
    const auto stream = make_preview_gif_stream();
    std::vector<std::uint8_t> ee_ram(stream.begin(), stream.end());
    retroshelf::EeGifGsRuntime runtime(ee_ram, width, height);
    runtime.dma().registers.chcr = 1U << 8U; // Start normal-mode DMA, direction EE -> GIF.
    runtime.dma().registers.madr = 0;
    runtime.dma().registers.qwc = static_cast<std::uint32_t>(stream.size() / 16U);
    if (!runtime.run_frame()) {
        g_preview_ready = false;
        return 0;
    }

    g_preview_framebuffer = runtime.framebuffer();
    g_preview_ready = true;
    return 1;
}

extern "C" const uint8_t *retroshelf_engine_framebuffer_pixels(void) {
    if (!g_preview_ready) return nullptr;
    return g_preview_framebuffer.rgba_bytes().data();
}

extern "C" uint32_t retroshelf_engine_framebuffer_width(void) {
    return g_preview_ready ? static_cast<uint32_t>(g_preview_framebuffer.width()) : 0U;
}

extern "C" uint32_t retroshelf_engine_framebuffer_height(void) {
    return g_preview_ready ? static_cast<uint32_t>(g_preview_framebuffer.height()) : 0U;
}

extern "C" uint32_t retroshelf_engine_abi_version(void) {
    return 1U;
}

extern "C" const char *retroshelf_engine_status_message(void) {
    return "Development foundation only; BIOS boot and game rendering are not implemented.";
}

extern "C" int32_t retroshelf_engine_can_boot_games(void) {
    return 0;
}

extern "C" int32_t retroshelf_engine_inspect_bios_image(
    const char *path, uint64_t *size_bytes, int32_t *plausible_size) {
    if (size_bytes) *size_bytes = 0;
    if (plausible_size) *plausible_size = 0;
    if (path == nullptr || path[0] == '\0') return 0;

    retroshelf::BiosImageInfo info;
    std::string error;
    if (!retroshelf::BiosImageValidator::inspect(std::filesystem::path(path), info, &error))
        return 0;
    if (size_bytes) *size_bytes = info.size_bytes;
    if (plausible_size) *plausible_size = info.plausible_size ? 1 : 0;
    return 1;
}

extern "C" int32_t retroshelf_engine_validate_disc_boot_image(const char *path) {
    if (path == nullptr || path[0] == '\0') return 0;

    retroshelf::Iso9660Disc disc;
    std::string error;
    if (!disc.open(std::filesystem::path(path), &error)) return 0;

    std::string executable_path;
    retroshelf::Elf32MipsImage image;
    return retroshelf::load_ps2_boot_image(disc, executable_path, image, &error) ? 1 : 0;
}

extern "C" int32_t retroshelf_engine_run_bios_reset_vector(
    const char *path, uint64_t instruction_budget,
    uint64_t *instructions_executed, uint64_t *final_pc, int32_t *stop_reason) {
    g_last_trace.clear();
    g_last_execution_message.clear();
    if (instructions_executed) *instructions_executed = 0;
    if (final_pc) *final_pc = 0;
    if (stop_reason) *stop_reason = -1;
    if (path == nullptr || path[0] == 0) return 0;

    std::ifstream input(std::filesystem::path(path), std::ios::binary);
    if (!input) return 0;
    input.seekg(0, std::ios::end);
    const std::streamoff length = input.tellg();
    if (length <= 0 || static_cast<std::uint64_t>(length) >
                            retroshelf::Ps2EeMemoryMap::BiosRomWindowSize)
        return 0;
    input.seekg(0, std::ios::beg);
    std::vector<std::uint8_t> image(static_cast<std::size_t>(length));
    if (!input.read(reinterpret_cast<char *>(image.data()), length)) return 0;

    retroshelf::Ps2EeMemoryMap memory;
    std::string error;
    if (!memory.load_bios_image(image, &error)) return 0;

    retroshelf::Cpu cpu;
    retroshelf::SystemBus bus(memory);
    auto intc = std::make_shared<retroshelf::EeInterruptController>();
    auto timers = std::make_shared<retroshelf::EeTimerBlock>();
    if (!bus.map_mmio(retroshelf::EeTimerBlock::RegisterBase,
                      retroshelf::EeTimerBlock::RegisterSize, timers, &error) ||
        !bus.map_mmio(retroshelf::EeInterruptController::RegisterBase,
                      retroshelf::EeInterruptController::RegisterSize, intc, &error))
        return 0;

    // Expose the first implemented guest-programmable DMA path. The GIF
    // runtime reads the same EE memory map while the CPU sees channel/global
    // registers through this execution bus. DMAC INT1 is sampled separately
    // from INTC INT0 and reflected in COP0 Cause.IP2 by the runner.
    auto gif_runtime = std::make_shared<retroshelf::EeGifGsRuntime>(memory, 320, 240);
    auto dmac_global = std::make_shared<retroshelf::EeDmacGlobalRegisters>();
    auto vif1 = std::make_shared<retroshelf::EeVif1Registers>();
    auto vif1_fifo = std::make_shared<retroshelf::EeVif1Fifo>(*vif1);
    auto vu1_memory = std::make_shared<retroshelf::Vu1Memory>();
    auto vif1_decoder = std::make_shared<retroshelf::EeVif1CommandDecoder>(
        *vif1, *vu1_memory);
    auto vif1_dma = std::make_shared<retroshelf::EeVif1DmacChannel1>(
        bus, *vif1_fifo, *vif1_decoder, *dmac_global);
    auto gif_channel = std::make_shared<retroshelf::EeGifDmacChannel2>(
        *gif_runtime, *dmac_global);
    if (!bus.map_mmio(retroshelf::EeGifDmacChannel2::RegisterBase,
                      retroshelf::EeGifDmacChannel2::RegisterSize, gif_channel, &error) ||
        !bus.map_mmio(retroshelf::EeDmacGlobalRegisters::RegisterBase,
                      retroshelf::EeDmacGlobalRegisters::RegisterSize, dmac_global, &error) ||
        !bus.map_mmio(retroshelf::EeVif1Registers::RegisterBase,
                      retroshelf::EeVif1Registers::RegisterSize, vif1, &error) ||
        !bus.map_mmio(retroshelf::EeVif1Fifo::RegisterBase,
                      retroshelf::EeVif1Fifo::RegisterSize, vif1_fifo, &error) ||
        !bus.map_mmio(retroshelf::EeVif1DmacChannel1::RegisterBase,
                      retroshelf::EeVif1DmacChannel1::RegisterSize, vif1_dma, &error))
        return 0;

    const std::uint64_t budget = std::min<std::uint64_t>(instruction_budget, 1000000U);
    retroshelf::EeExecutionRunner runner(cpu, memory, bus, *intc, *timers, *dmac_global);
    // Exercise the reset vector with the currently modelled EE timer and INTC
    // devices connected. This remains a bounded smoke test, not a full BIOS boot.
    const auto result = runner.run_from_bios_reset_vector(static_cast<std::size_t>(budget));
    g_last_trace = result.tail_trace;
    g_last_execution_message = result.message;

    if (instructions_executed)
        *instructions_executed = static_cast<std::uint64_t>(result.instructions_executed);
    if (final_pc) *final_pc = result.final_pc;
    if (stop_reason) {
        switch (result.reason) {
            case retroshelf::EeExecutionRunner::StopReason::InstructionLimit:
                *stop_reason = 0;
                break;
            case retroshelf::EeExecutionRunner::StopReason::CpuExceptionOrUnsupportedInstruction:
                *stop_reason = 1;
                break;
            case retroshelf::EeExecutionRunner::StopReason::InvalidInstructionFetch:
                *stop_reason = 2;
                break;
            case retroshelf::EeExecutionRunner::StopReason::NotStarted:
            case retroshelf::EeExecutionRunner::StopReason::NoInstructionsRequested:
            case retroshelf::EeExecutionRunner::StopReason::ExecutionError:
                *stop_reason = 3;
                break;
        }
    }
    return 1;
}

extern "C" uint64_t retroshelf_engine_trace_count(void) {
    return static_cast<uint64_t>(g_last_trace.size());
}

extern "C" uint64_t retroshelf_engine_trace_pc(uint64_t index) {
    return index < g_last_trace.size() ? g_last_trace[static_cast<std::size_t>(index)].pc : 0U;
}

extern "C" uint32_t retroshelf_engine_trace_instruction(uint64_t index) {
    return index < g_last_trace.size() ? g_last_trace[static_cast<std::size_t>(index)].instruction : 0U;
}

extern "C" int32_t retroshelf_engine_trace_fetched(uint64_t index) {
    if (index >= g_last_trace.size()) return -1;
    return g_last_trace[static_cast<std::size_t>(index)].fetched ? 1 : 0;
}

extern "C" int32_t retroshelf_engine_trace_exception_taken(uint64_t index) {
    return index < g_last_trace.size() && g_last_trace[static_cast<std::size_t>(index)].exception_taken ? 1 : 0;
}
extern "C" uint32_t retroshelf_engine_trace_exception_code(uint64_t index) {
    return index < g_last_trace.size() ? g_last_trace[static_cast<std::size_t>(index)].exception_code : 0U;
}
extern "C" uint64_t retroshelf_engine_trace_bad_vaddr(uint64_t index) {
    return index < g_last_trace.size() ? g_last_trace[static_cast<std::size_t>(index)].bad_vaddr : 0U;
}
extern "C" int32_t retroshelf_engine_trace_memory_access(uint64_t index) {
    return index < g_last_trace.size() && g_last_trace[static_cast<std::size_t>(index)].memory_access ? 1 : 0;
}
extern "C" int32_t retroshelf_engine_trace_memory_store(uint64_t index) {
    return index < g_last_trace.size() && g_last_trace[static_cast<std::size_t>(index)].memory_store ? 1 : 0;
}
extern "C" uint32_t retroshelf_engine_trace_memory_width(uint64_t index) {
    return index < g_last_trace.size() ? g_last_trace[static_cast<std::size_t>(index)].memory_width : 0U;
}
extern "C" uint32_t retroshelf_engine_trace_base_register(uint64_t index) {
    return index < g_last_trace.size() ? g_last_trace[static_cast<std::size_t>(index)].base_register : 0U;
}
extern "C" uint32_t retroshelf_engine_trace_target_register(uint64_t index) {
    return index < g_last_trace.size() ? g_last_trace[static_cast<std::size_t>(index)].target_register : 0U;
}
extern "C" int32_t retroshelf_engine_trace_signed_immediate(uint64_t index) {
    return index < g_last_trace.size() ? g_last_trace[static_cast<std::size_t>(index)].signed_immediate : 0;
}
extern "C" uint64_t retroshelf_engine_trace_base_register_value(uint64_t index) {
    return index < g_last_trace.size() ? g_last_trace[static_cast<std::size_t>(index)].base_register_value : 0U;
}
extern "C" uint64_t retroshelf_engine_trace_effective_address(uint64_t index) {
    return index < g_last_trace.size() ? g_last_trace[static_cast<std::size_t>(index)].effective_address : 0U;
}

extern "C" const char *retroshelf_engine_last_execution_message(void) {
    return g_last_execution_message.c_str();
}

extern "C" int32_t retroshelf_engine_run_disc_subset(
    const char *path,
    uint64_t instruction_budget,
    uint64_t *instructions_executed,
    uint64_t *final_pc,
    int32_t *stop_reason) {
    g_last_trace.clear();
    g_last_execution_message.clear();
    if (instructions_executed) *instructions_executed = 0;
    if (final_pc) *final_pc = 0;
    if (stop_reason) *stop_reason = -1;
    if (path == nullptr || path[0] == '\0') return 0;

    retroshelf::Iso9660Disc disc;
    std::string error;
    if (!disc.open(std::filesystem::path(path), &error)) return 0;

    retroshelf::Ps2EeMemoryMap memory;
    retroshelf::Cpu cpu;
    const std::size_t budget = static_cast<std::size_t>(
        std::min<uint64_t>(instruction_budget,
                           static_cast<uint64_t>(std::numeric_limits<std::size_t>::max())));
    const auto result = retroshelf::load_and_execute_ps2_disc(disc, memory, cpu, budget);
    if (!result.image_loaded) return 0;
    g_last_trace = result.execution.tail_trace;
    g_last_execution_message = result.execution.message;

    if (instructions_executed)
        *instructions_executed = static_cast<uint64_t>(result.execution.instructions_executed);
    if (final_pc) *final_pc = result.execution.final_pc;
    if (stop_reason) {
        switch (result.execution.reason) {
            case retroshelf::EeExecutionRunner::StopReason::InstructionLimit:
                *stop_reason = 0;
                break;
            case retroshelf::EeExecutionRunner::StopReason::CpuExceptionOrUnsupportedInstruction:
                *stop_reason = 1;
                break;
            case retroshelf::EeExecutionRunner::StopReason::InvalidInstructionFetch:
                *stop_reason = 2;
                break;
            case retroshelf::EeExecutionRunner::StopReason::NotStarted:
            case retroshelf::EeExecutionRunner::StopReason::NoInstructionsRequested:
            case retroshelf::EeExecutionRunner::StopReason::ExecutionError:
                *stop_reason = 3;
                break;
        }
    }
    return 1;
}
