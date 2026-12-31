#include "retroshelf/ee_execution_runner.hpp"
#include "retroshelf/system_bus.hpp"
#include "retroshelf/ee_interrupt_controller.hpp"
#include "retroshelf/ee_timer.hpp"

namespace retroshelf {
namespace {
bool canonicalize_instruction_address(std::uint64_t address, std::uint32_t& normalized) {
    if (address <= 0xFFFFFFFFULL) {
        normalized = static_cast<std::uint32_t>(address);
        return true;
    }
    const std::uint32_t low = static_cast<std::uint32_t>(address);
    if ((address >> 32U) != 0xFFFFFFFFULL || (low & 0x80000000U) == 0U)
        return false;
    normalized = low;
    return true;
}

bool canonicalize_data_address(std::uint64_t address, std::uint32_t& normalized) {
    if (address <= 0xFFFFFFFFULL) {
        normalized = static_cast<std::uint32_t>(address);
        return true;
    }
    const std::uint32_t low = static_cast<std::uint32_t>(address);
    if ((address >> 32U) != 0xFFFFFFFFULL || (low & 0x80000000U) == 0U)
        return false;
    normalized = low;
    return true;
}

bool decode_memory_operand(std::uint32_t instruction, std::size_t& width,
                           bool& store) {
    const std::uint32_t opcode = (instruction >> 26U) & 0x3FU;
    switch (opcode) {
    case 0x20U: width = 1U; store = false; return true; // LB
    case 0x21U: width = 2U; store = false; return true; // LH
    case 0x23U: width = 4U; store = false; return true; // LW
    case 0x24U: width = 1U; store = false; return true; // LBU
    case 0x25U: width = 2U; store = false; return true; // LHU
    case 0x27U: width = 4U; store = false; return true; // LWU
    case 0x28U: width = 1U; store = true; return true; // SB
    case 0x29U: width = 2U; store = true; return true; // SH
    case 0x2BU: width = 4U; store = true; return true; // SW
    case 0x37U: width = 8U; store = false; return true; // LD
    case 0x3FU: width = 8U; store = true; return true; // SD
    case 0x1EU: // LQ
        width = 16U;
        store = false;
        return true;
    case 0x1FU: // SQ
        width = 16U;
        store = true;
        return true;
    case 0x32U: // LWC2 / LQC2
        width = 16U;
        store = false;
        return true;
    case 0x3AU: // SWC2 / SQC2
        width = 16U;
        store = true;
        return true;
    default:
        return false;
    }
}

EeExecutionRunner::TraceEntry::MainRamRegion classify_main_ram_region(
    std::uint32_t normalized_address) {
    std::uint32_t physical = normalized_address;
    if (normalized_address >= Ps2EeMemoryMap::Kseg0Base && normalized_address < 0xC0000000U)
        physical = normalized_address & Ps2EeMemoryMap::SegmentMask;
    if (physical >= Ps2EeMemoryMap::MainRamAcceleratedBase &&
        physical < Ps2EeMemoryMap::MainRamAcceleratedEnd)
        return EeExecutionRunner::TraceEntry::MainRamRegion::Accelerated;
    if (physical >= Ps2EeMemoryMap::MainRamMirrorBase &&
        physical < Ps2EeMemoryMap::MainRamMirrorBase + Ps2EeMemoryMap::MainRamSize)
        return EeExecutionRunner::TraceEntry::MainRamRegion::Mirror;
    if (physical < Ps2EeMemoryMap::MainRamSize)
        return EeExecutionRunner::TraceEntry::MainRamRegion::Main;
    return EeExecutionRunner::TraceEntry::MainRamRegion::NotMainRam;
}
} // namespace

EeExecutionRunner::EeExecutionRunner(Cpu& cpu, Ps2EeMemoryMap& memory)
    : cpu_(cpu), memory_(memory) {}

EeExecutionRunner::EeExecutionRunner(Cpu& cpu, Ps2EeMemoryMap& memory, SystemBus& bus)
    : cpu_(cpu), memory_(memory), bus_(&bus) {}

EeExecutionRunner::EeExecutionRunner(Cpu& cpu, Ps2EeMemoryMap& memory,
                                     SystemBus& bus, EeInterruptController& intc)
    : cpu_(cpu), memory_(memory), bus_(&bus), intc_(&intc) {}

EeExecutionRunner::EeExecutionRunner(Cpu& cpu, Ps2EeMemoryMap& memory,
                                     SystemBus& bus, EeInterruptController& intc,
                                     EeTimerBlock& timers)
    : cpu_(cpu), memory_(memory), bus_(&bus), intc_(&intc), timers_(&timers) {}

EeExecutionRunner::EeExecutionRunner(Cpu& cpu, Ps2EeMemoryMap& memory,
                                     SystemBus& bus, EeDmacInterruptSource& dmac)
    : cpu_(cpu), memory_(memory), bus_(&bus), dmac_(&dmac) {}

EeExecutionRunner::EeExecutionRunner(Cpu& cpu, Ps2EeMemoryMap& memory,
                                     SystemBus& bus, EeInterruptController& intc,
                                     EeTimerBlock& timers, EeDmacInterruptSource& dmac)
    : cpu_(cpu), memory_(memory), bus_(&bus), intc_(&intc), timers_(&timers),
      dmac_(&dmac) {}

EeExecutionRunner::Result EeExecutionRunner::run_from_bios_reset_vector(std::size_t instruction_budget) {
    cpu_.reset();
    cpu_.set_bootstrap_exception_vectors_enabled(true);
    cpu_.set_pc(BiosResetVector);
    return run(instruction_budget);
}

EeExecutionRunner::Result EeExecutionRunner::run(std::size_t instruction_budget) {
    Result result;
    result.final_pc = cpu_.pc();
    result.trace.reserve(instruction_budget < TraceCapacity ? instruction_budget : TraceCapacity);
    result.tail_trace.reserve(instruction_budget < TraceCapacity ? instruction_budget : TraceCapacity);
    if (instruction_budget == 0) {
        result.reason = StopReason::NoInstructionsRequested;
        result.message = "Instruction budget is zero; no instructions executed.";
        return result;
    }

    for (std::size_t i = 0; i < instruction_budget; ++i) {
        const std::uint64_t instruction_pc = cpu_.pc();
        const bool delay_slot = cpu_.in_delay_slot();
        std::uint64_t raw_instruction = 0;
        std::uint32_t fetch_address = 0;
        std::string fetch_error;
        const bool fetched = canonicalize_instruction_address(instruction_pc, fetch_address) &&
            memory_.read(fetch_address, 4, raw_instruction, &fetch_error);

        std::string error;
        cpu_.set_ee_interrupt_pending(intc_ != nullptr && intc_->active_pending() != 0U);
        // DMAC INT1 is a separate EE interrupt input from INTC INT0. It is
        // reflected in COP0 Cause.IP2 (bit 11), not INTC_STAT.
        cpu_.set_ee_dmac_interrupt_pending(dmac_ != nullptr && dmac_->int1_pending());
        const bool instruction_completed = bus_ != nullptr
            ? cpu_.step_from_ee_bus(memory_, *bus_, &error)
            : cpu_.step_from_ee_memory(memory_, &error);
        // The subset interpreter has no per-opcode cycle table yet. Charge
        // one deterministic EE cycle per attempted instruction until timing
        // metadata exists; this wires events without claiming clock accuracy.
        cpu_.advance_ee_cycles(1U);
        if (timers_ != nullptr) {
            timers_->advance_cycles(1U);
            if (intc_ != nullptr) {
                const std::uint32_t pending = timers_->pending_interrupts();
                for (std::uint32_t channel = 0; channel < 4U; ++channel) {
                    if ((pending & (1U << channel)) != 0U)
                        intc_->raise_interrupt(9U + channel);
                }
            }
        }
        const std::uint64_t active_exception_vector =
            (cpu_.cop0_status() & Cpu::StatusBev) != 0U
                ? Cpu::BootstrapGeneralExceptionVector
                : Cpu::GeneralExceptionVector;
        const bool exception_taken = !instruction_completed &&
            instruction_pc != active_exception_vector &&
            cpu_.pc() == active_exception_vector &&
            (cpu_.cop0_status() & Cpu::StatusExl) != 0U;
        const std::uint32_t cause = cpu_.cop0_cause();
        TraceEntry entry;
        entry.pc = instruction_pc;
        entry.instruction = static_cast<std::uint32_t>(raw_instruction);
        entry.fetched = fetched;
        entry.delay_slot = delay_slot;
        entry.instruction_completed = instruction_completed;
        entry.exception_taken = exception_taken;
        entry.exception_code = exception_taken ? ((cause >> 2U) & 0x1FU) : 0U;
        entry.exception_in_delay_slot = exception_taken && ((cause & Cpu::CauseBd) != 0U);
        entry.exception_epc = exception_taken ? cpu_.cop0_epc() : 0U;
        entry.bad_vaddr = exception_taken ? cpu_.cop0_bad_vaddr() : 0U;
        entry.next_pc = cpu_.next_pc();
        entry.cop0_status = cpu_.cop0_status();
        std::size_t memory_width = 0;
        bool memory_store = false;
        if (decode_memory_operand(entry.instruction, memory_width, memory_store)) {
            entry.memory_operand_valid = true;
            entry.memory_store = memory_store;
            entry.memory_access_width = memory_width;
            entry.memory_base_register = static_cast<std::uint8_t>((entry.instruction >> 21U) & 0x1FU);
            entry.memory_target_register = static_cast<std::uint8_t>((entry.instruction >> 16U) & 0x1FU);
            entry.memory_immediate =
                static_cast<std::int16_t>(static_cast<std::uint16_t>(entry.instruction & 0xFFFFU));
            entry.memory_base_value = cpu_.reg(entry.memory_base_register);
            entry.memory_effective_address = entry.memory_base_value +
                static_cast<std::uint64_t>(static_cast<std::int64_t>(entry.memory_immediate));

            std::uint32_t effective32 = 0;
            if (canonicalize_data_address(entry.memory_effective_address, effective32)) {
                entry.memory_effective_address_canonical32 = true;
                entry.memory_effective_address_32 = effective32;
                entry.memory_main_ram_region = classify_main_ram_region(effective32);
                std::uint32_t physical = effective32;
                if (effective32 >= Ps2EeMemoryMap::Kseg0Base && effective32 < 0xC0000000U)
                    physical = effective32 & Ps2EeMemoryMap::SegmentMask;
                std::size_t offset = 0;
                bool in_main_ram_window = false;
                if (physical >= Ps2EeMemoryMap::MainRamAcceleratedBase &&
                    physical < Ps2EeMemoryMap::MainRamAcceleratedEnd) {
                    offset = static_cast<std::size_t>(physical - 0x30000000U);
                    in_main_ram_window = true;
                } else {
                    if (physical >= Ps2EeMemoryMap::MainRamMirrorBase &&
                        physical < Ps2EeMemoryMap::MainRamMirrorBase + Ps2EeMemoryMap::MainRamSize) {
                        physical -= Ps2EeMemoryMap::MainRamMirrorBase;
                    }
                    if (physical < Ps2EeMemoryMap::MainRamSize) {
                        offset = static_cast<std::size_t>(physical);
                        in_main_ram_window = true;
                    }
                }
                entry.memory_main_ram_in_range =
                    in_main_ram_window &&
                    memory_width <= memory_.main_ram_size() &&
                    offset <= memory_.main_ram_size() - memory_width;
                entry.memory_main_ram_offset = entry.memory_main_ram_in_range ? offset : 0U;
                entry.memory_main_ram_aligned =
                    (effective32 & static_cast<std::uint32_t>(memory_width - 1U)) == 0U;
            }
        }
        if (result.trace.size() < TraceCapacity)
            result.trace.push_back(entry);
        if (result.tail_trace.size() == TraceCapacity)
            result.tail_trace.erase(result.tail_trace.begin());
        result.tail_trace.push_back(entry);

        if (!instruction_completed) {
            // A fetched instruction can raise an architected exception (for
            // example SYSCALL, BREAK, or an address fault). The CPU has already
            // moved PC to the exception vector; let the handler execute within
            // the same bounded run. Unsupported opcodes also vector today, but
            // remain a diagnostic stop rather than being mistaken for a valid
            // exception path.
            const std::uint64_t active_exception_vector =
                (cpu_.cop0_status() & Cpu::StatusBev) != 0U
                    ? Cpu::BootstrapGeneralExceptionVector
                    : Cpu::GeneralExceptionVector;
            const bool entered_exception_handler =
                instruction_pc != active_exception_vector &&
                cpu_.pc() == active_exception_vector &&
                error.rfind("Unsupported instruction", 0) != 0;
            if (entered_exception_handler) {
                continue;
            }

            result.instructions_executed = i;
            result.final_pc = cpu_.pc();
            result.message = error.empty() ? "EE instruction execution stopped." : error;
            result.reason = !fetched
                ? StopReason::InvalidInstructionFetch
                : ((cpu_.pc() == active_exception_vector)
                    ? StopReason::CpuExceptionOrUnsupportedInstruction
                    : StopReason::ExecutionError);
            return result;
        }
    }

    result.instructions_executed = instruction_budget;
    result.final_pc = cpu_.pc();
    result.reason = StopReason::InstructionLimit;
    result.message = "Instruction budget reached; execution paused safely.";
    return result;
}

} // namespace retroshelf
