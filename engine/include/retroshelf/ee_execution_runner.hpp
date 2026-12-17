#pragma once

#include "retroshelf/cpu.hpp"
#include "retroshelf/ee_dmac_interrupt_source.hpp"
#include "retroshelf/ps2_ee_memory_map.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace retroshelf {

class SystemBus;
class EeInterruptController;
class EeTimerBlock;


// Bounded interpreter loop for the currently implemented EE instruction subset.
// This is a development runner, not a complete PS2 hardware/BIOS implementation.
class EeExecutionRunner {
public:
    enum class StopReason {
        NotStarted,
        InstructionLimit,
        NoInstructionsRequested,
        CpuExceptionOrUnsupportedInstruction,
        InvalidInstructionFetch,
        ExecutionError
    };

    struct TraceEntry {
        enum class MainRamRegion : std::uint8_t {
            NotMainRam = 0,
            Main = 1,
            Mirror = 2,
            Accelerated = 3
        };

        std::uint64_t pc{0};
        std::uint32_t instruction{0};
        bool fetched{false};
        bool delay_slot{false};
        bool instruction_completed{false};
        bool exception_taken{false};
        std::uint32_t exception_code{0};
        bool exception_in_delay_slot{false};
        std::uint64_t exception_epc{0};
        std::uint64_t bad_vaddr{0};
        std::uint64_t next_pc{0};
        std::uint32_t cop0_status{0};
        bool memory_operand_valid{false};
        std::uint8_t memory_base_register{0};
        std::uint8_t memory_target_register{0};
        std::int16_t memory_immediate{0};
        std::uint64_t memory_base_value{0};
        std::uint64_t memory_effective_address{0};
        bool memory_effective_address_canonical32{false};
        std::uint32_t memory_effective_address_32{0};
        std::size_t memory_access_width{0};
        bool memory_store{false};
        MainRamRegion memory_main_ram_region{MainRamRegion::NotMainRam};
        bool memory_main_ram_in_range{false};
        bool memory_main_ram_aligned{false};
        std::size_t memory_main_ram_offset{0};
    };

    static constexpr std::size_t TraceCapacity = 256;
    static constexpr std::uint32_t BiosResetVector = 0xBFC00000U;

    struct Result {
        std::size_t instructions_executed{0};
        StopReason reason{StopReason::NotStarted};
        std::uint64_t final_pc{0};
        std::string message;
        // First and last TraceCapacity attempted instructions. Keeping both
        // windows bounded makes long BIOS diagnostics useful without unbounded
        // memory growth.
        std::vector<TraceEntry> trace;
        std::vector<TraceEntry> tail_trace;
    };

    EeExecutionRunner(Cpu& cpu, Ps2EeMemoryMap& memory);
    EeExecutionRunner(Cpu& cpu, Ps2EeMemoryMap& memory, SystemBus& bus);
    EeExecutionRunner(Cpu& cpu, Ps2EeMemoryMap& memory, SystemBus& bus,
                      EeInterruptController& intc);
    EeExecutionRunner(Cpu& cpu, Ps2EeMemoryMap& memory, SystemBus& bus,
                      EeInterruptController& intc, EeTimerBlock& timers);
    EeExecutionRunner(Cpu& cpu, Ps2EeMemoryMap& memory, SystemBus& bus,
                      EeInterruptController& intc, EeTimerBlock& timers,
                      EeDmacInterruptSource& dmac);
    EeExecutionRunner(Cpu& cpu, Ps2EeMemoryMap& memory, SystemBus& bus,
                      EeDmacInterruptSource& dmac);
    Result run(std::size_t instruction_budget);

    // Reset the interpreter state and begin fetching at the EE BIOS reset vector.
    // This is a convenient entry point for the current subset CPU, not a claim
    // that the full PS2 reset state or BIOS boot process is implemented.
    Result run_from_bios_reset_vector(std::size_t instruction_budget);

private:
    Cpu& cpu_;
    Ps2EeMemoryMap& memory_;
    SystemBus* bus_{nullptr};
    EeInterruptController* intc_{nullptr};
    EeTimerBlock* timers_{nullptr};
    EeDmacInterruptSource* dmac_{nullptr};
};

} // namespace retroshelf
