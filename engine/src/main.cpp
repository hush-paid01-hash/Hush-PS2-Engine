#include "retroshelf/cpu.hpp"
#include "retroshelf/ee_execution_runner.hpp"
#include "retroshelf/iso9660_disc.hpp"
#include "retroshelf/ps2_disc_execution.hpp"
#include "retroshelf/ps2_ee_memory_map.hpp"
#include "retroshelf/system_bus.hpp"
#include "retroshelf/ee_interrupt_controller.hpp"
#include "retroshelf/ee_timer.hpp"
#include "retroshelf/ee_gif_dmac.hpp"
#include "retroshelf/ee_vif1.hpp"
#include "retroshelf/ee_vif1_command_decoder.hpp"
#include "retroshelf/ee_vif1_dmac.hpp"
#include "retroshelf/vu1_memory.hpp"
#include "retroshelf/ee_gif_gs_runtime.hpp"
#include <memory>

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

namespace {
constexpr std::size_t DefaultBudget = 10000;

const char* decode_opcode(std::uint32_t instruction) {
    const std::uint32_t opcode = (instruction >> 26U) & 0x3FU;
    switch (opcode) {
        case 0x00: {
            const std::uint32_t funct = instruction & 0x3FU;
            switch (funct) {
                case 0x0C: return "SYSCALL";
                case 0x0D: return "BREAK";
                case 0x08: return "JR";
                case 0x09: return "JALR";
                case 0x21: return "ADDU";
                default: return "SPECIAL";
            }
        }
        case 0x01: return "REGIMM";
        case 0x02: return "J";
        case 0x03: return "JAL";
        case 0x04: return "BEQ";
        case 0x05: return "BNE";
        case 0x06: return "BLEZ";
        case 0x07: return "BGTZ";
        case 0x08: return "ADDI";
        case 0x09: return "ADDIU";
        case 0x0D: return "ORI";
        case 0x0F: return "LUI";
        case 0x1E: return "LQ";
        case 0x1F: return "SQ";
        case 0x20: return "LB";
        case 0x21: return "LH";
        case 0x23: return "LW";
        case 0x24: return "LBU";
        case 0x25: return "LHU";
        case 0x27: return "LWU";
        case 0x28: return "SB";
        case 0x29: return "SH";
        case 0x2B: return "SW";
        case 0x31: return "LWC1";
        case 0x32: return "LQC2";
        case 0x37: return "LD";
        case 0x39: return "SWC1";
        case 0x3A: return "SQC2";
        case 0x3F: return "SD";
        default: return "UNKNOWN";
    }
}

const char* main_ram_region_name(retroshelf::EeExecutionRunner::TraceEntry::MainRamRegion region) {
    using Region = retroshelf::EeExecutionRunner::TraceEntry::MainRamRegion;
    switch (region) {
        case Region::Main: return "main";
        case Region::Mirror: return "mirror";
        case Region::Accelerated: return "accelerated";
        case Region::NotMainRam: return "not-main-ram";
    }
    return "not-main-ram";
}

const char* stop_reason(retroshelf::EeExecutionRunner::StopReason reason) {
    using Reason = retroshelf::EeExecutionRunner::StopReason;
    switch (reason) {
        case Reason::InstructionLimit: return "instruction limit reached";
        case Reason::NoInstructionsRequested: return "zero instruction budget";
        case Reason::CpuExceptionOrUnsupportedInstruction: return "CPU exception or unsupported instruction";
        case Reason::InvalidInstructionFetch: return "invalid instruction fetch";
        case Reason::ExecutionError: return "execution error";
        case Reason::NotStarted: return "not started";
    }
    return "unknown";
}

void print_trace(const retroshelf::EeExecutionRunner::Result& result) {
    std::cout << "Instructions executed: " << result.instructions_executed << "\n"
              << "Final PC: 0x" << std::hex << result.final_pc << std::dec << "\n"
              << "Stop reason: " << stop_reason(result.reason) << "\n"
              << "Detail: " << result.message << "\n";
    const auto print_entries = [](const char* label,
                                  const std::vector<retroshelf::EeExecutionRunner::TraceEntry>& entries) {
        std::cout << label << " (" << entries.size() << "):\n";
        for (const auto& entry : entries) {
            std::cout << "PC=0x" << std::hex << std::setw(8) << std::setfill('0') << entry.pc
                      << " instruction=0x" << std::setw(8) << entry.instruction
                      << " opcode=" << decode_opcode(entry.instruction)
                      << std::dec << " fetched=" << (entry.fetched ? "yes" : "no")
                      << " completed=" << (entry.instruction_completed ? "yes" : "no");
            if (entry.exception_taken)
                std::cout << " exception=" << entry.exception_code
                          << " EPC=0x" << std::hex << entry.exception_epc
                          << " BadVAddr=0x" << entry.bad_vaddr
                          << std::dec;
            if (entry.memory_operand_valid) {
                std::cout << " mem={base=r" << static_cast<unsigned>(entry.memory_base_register)
                          << ":0x" << std::hex << entry.memory_base_value
                          << " imm=" << std::dec << entry.memory_immediate
                          << " eff=0x" << std::hex << entry.memory_effective_address
                          << " width=" << std::dec << entry.memory_access_width
                          << " dir=" << (entry.memory_store ? "store" : "load");
                if (entry.memory_effective_address_canonical32) {
                    std::cout << " addr32=0x" << std::hex << entry.memory_effective_address_32
                              << " main_ram_region="
                              << main_ram_region_name(entry.memory_main_ram_region)
                              << " in_range=" << (entry.memory_main_ram_in_range ? "yes" : "no")
                              << " aligned=" << (entry.memory_main_ram_aligned ? "yes" : "no");
                    if (entry.memory_main_ram_in_range)
                        std::cout << " offset=0x" << entry.memory_main_ram_offset;
                } else {
                    std::cout << " addr32=non-canonical";
                }
                std::cout << "}";
            }
            std::cout << "\n";
        }
    };
    print_entries("First trace entries", result.trace);
    print_entries("Last trace entries", result.tail_trace);
}

bool parse_budget(const char* text, std::size_t& budget) {
    try {
        const auto parsed = std::stoull(text);
        if (parsed == 0 || parsed > 1000000ULL) return false;
        budget = static_cast<std::size_t>(parsed);
        return true;
    } catch (...) {
        return false;
    }
}

int run_bios(const std::string& path, std::size_t budget) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        std::cerr << "Cannot open BIOS image: " << path << "\n";
        return 2;
    }
    std::vector<std::uint8_t> image((std::istreambuf_iterator<char>(input)),
                                    std::istreambuf_iterator<char>());
    retroshelf::Ps2EeMemoryMap memory;
    std::string error;
    if (!memory.load_bios_image(image, &error)) {
        std::cerr << "Cannot map BIOS image: " << error << "\n";
        return 2;
    }
    retroshelf::Cpu cpu;
    retroshelf::SystemBus bus(memory);
    auto intc = std::make_shared<retroshelf::EeInterruptController>();
    auto timers = std::make_shared<retroshelf::EeTimerBlock>();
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
    if (!bus.map_mmio(retroshelf::EeInterruptController::RegisterBase,
                      retroshelf::EeInterruptController::RegisterSize, intc, &error) ||
        !bus.map_mmio(retroshelf::EeTimerBlock::RegisterBase,
                      retroshelf::EeTimerBlock::RegisterSize, timers, &error) ||
        !bus.map_mmio(retroshelf::EeGifDmacChannel2::RegisterBase,
                      retroshelf::EeGifDmacChannel2::RegisterSize, gif_channel, &error) ||
        !bus.map_mmio(retroshelf::EeDmacGlobalRegisters::RegisterBase,
                      retroshelf::EeDmacGlobalRegisters::RegisterSize, dmac_global, &error) ||
        !bus.map_mmio(retroshelf::EeVif1Registers::RegisterBase,
                      retroshelf::EeVif1Registers::RegisterSize, vif1, &error) ||
        !bus.map_mmio(retroshelf::EeVif1Fifo::RegisterBase,
                      retroshelf::EeVif1Fifo::RegisterSize, vif1_fifo, &error) ||
        !bus.map_mmio(retroshelf::EeVif1DmacChannel1::RegisterBase,
                      retroshelf::EeVif1DmacChannel1::RegisterSize, vif1_dma, &error)) {
        std::cerr << "Cannot map EE diagnostic devices: " << error << "\n";
        return 2;
    }
    retroshelf::EeExecutionRunner runner(cpu, memory, bus, *intc, *timers, *dmac_global);
    const auto result = runner.run_from_bios_reset_vector(budget);
    std::cout << "BIOS reset-vector diagnostic with partial EE devices (not a complete firmware boot)\n";
    print_trace(result);
    return result.instructions_executed > 0 ? 0 : 3;
}

int run_disc(const std::string& path, std::size_t budget) {
    retroshelf::Iso9660Disc disc;
    std::string error;
    if (!disc.open(path, &error)) {
        std::cerr << "Cannot open PS2 disc image: " << error << "\n";
        return 2;
    }
    retroshelf::Ps2EeMemoryMap memory;
    retroshelf::Cpu cpu;
    const auto result = retroshelf::load_and_execute_ps2_disc(disc, memory, cpu, budget);
    if (!result.image_loaded) {
        std::cerr << "Disc ELF load failed: " << result.error << "\n";
        return 2;
    }
    std::cout << "Disc ELF subset diagnostic (not full PS2 game execution)\n"
              << "Executable: " << result.executable_path << "\n"
              << "ELF entry: 0x" << std::hex << result.entry_point << std::dec << "\n";
    print_trace(result.execution);
    return result.execution.instructions_executed > 0 ? 0 : 3;
}
} // namespace

int main(int argc, char** argv) {
    if (argc >= 3 && (std::string(argv[1]) == "--bios" ||
                      std::string(argv[1]) == "--disc")) {
        std::size_t budget = DefaultBudget;
        if (argc >= 4 && !parse_budget(argv[3], budget)) {
            std::cerr << "Budget must be between 1 and 1000000 instructions.\n";
            return 2;
        }
        return std::string(argv[1]) == "--bios"
            ? run_bios(argv[2], budget) : run_disc(argv[2], budget);
    }
    if (argc == 2 && (std::string(argv[1]) == "--help" ||
                      std::string(argv[1]) == "-h")) {
        std::cout << "Usage:\n"
                  << "  retroshelf-engine --bios BIOS_FILE [instruction-budget]\n"
                  << "  retroshelf-engine --disc GAME.iso [instruction-budget]\n"
                  << "  retroshelf-engine             (small CPU foundation demo)\n";
        return 0;
    }

    retroshelf::Cpu cpu;
    constexpr std::uint32_t load_seven = (0x09U << 26U) | (8U << 16U) | 7U;
    constexpr std::uint32_t load_five = (0x09U << 26U) | (9U << 16U) | 5U;
    constexpr std::uint32_t add = (8U << 21U) | (9U << 16U) | (10U << 11U) | 0x21U;
    if (!cpu.step(load_seven) || !cpu.step(load_five) || !cpu.step(add)) {
        std::cerr << "CPU demo failed to execute an instruction.\n";
        return 1;
    }
    std::cout << "RetroShelf engine foundation\n"
              << "Test calculation: 7 + 5 = " << cpu.reg(10) << "\n"
              << "Instructions tested: 3\n"
              << "Not a playable PS2 emulator yet. Use --help for BIOS/disc diagnostics.\n";
    return cpu.reg(10) == 12 ? 0 : 1;
}
