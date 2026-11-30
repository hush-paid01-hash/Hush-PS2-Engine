#include "retroshelf/ee_execution_runner.hpp"
#include "retroshelf/system_bus.hpp"
#include "retroshelf/ee_interrupt_controller.hpp"
#include "retroshelf/ee_timer.hpp"

namespace retroshelf {
namespace {
struct MemoryOpcodeInfo {
    bool is_memory_access{false};
    bool is_store{false};
    std::uint8_t width{0};
};

MemoryOpcodeInfo decode_memory_opcode(std::uint32_t instruction) {
    const std::uint32_t opcode = instruction >> 26U;
    switch (opcode) {
    case 0x1A: case 0x1B: return {true, false, 8}; // LDL/LDR
    case 0x1E: return {true, false, 16};          // LQ
    case 0x1F: return {true, true, 16};           // SQ
    case 0x20: case 0x24: return {true, false, 1}; // LB/LBU
    case 0x21: case 0x25: return {true, false, 2}; // LH/LHU
    case 0x22: case 0x26: return {true, false, 4}; // LWL/LWR
    case 0x23: case 0x27: return {true, false, 4}; // LW/LWU
    case 0x28: return {true, true, 1};             // SB
    case 0x29: return {true, true, 2};             // SH
    case 0x2A: case 0x2E: return {true, true, 4};  // SWL/SWR
    case 0x2B: return {true, true, 4};             // SW
    case 0x2C: case 0x2D: return {true, true, 8};  // SDL/SDR
    case 0x30: case 0x31: return {true, false, 4}; // LL/LWC1
    case 0x34: case 0x35: return {true, false, 8}; // LLD/LDC1
    case 0x36: return {true, false, 16};           // LQC2
    case 0x37: return {true, false, 8};            // LD
    case 0x38: case 0x39: return {true, true, 4};  // SC/SWC1
    case 0x3C: case 0x3D: return {true, true, 8};  // SCD/SDC1
    case 0x3E: return {true, true, 16};            // SQC2
    case 0x3F: return {true, true, 8};             // SD
    default: return {};
    }
}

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

        const std::uint32_t instruction_word = static_cast<std::uint32_t>(raw_instruction);
        const MemoryOpcodeInfo memory_opcode = fetched
            ? decode_memory_opcode(instruction_word) : MemoryOpcodeInfo{};
        const std::uint32_t base_register = (instruction_word >> 21U) & 0x1FU;
        const std::uint32_t target_register = (instruction_word >> 16U) & 0x1FU;
        const std::int16_t signed_immediate =
            static_cast<std::int16_t>(instruction_word & 0xFFFFU);
        const std::uint64_t base_register_value = cpu_.reg(base_register);
        const std::uint64_t effective_address = base_register_value +
            static_cast<std::uint64_t>(static_cast<std::int64_t>(signed_immediate));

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
        entry.memory_access = memory_opcode.is_memory_access;
        entry.memory_store = memory_opcode.is_store;
        entry.memory_width = memory_opcode.width;
        entry.base_register = static_cast<std::uint8_t>(base_register);
        entry.target_register = static_cast<std::uint8_t>(target_register);
        entry.signed_immediate = signed_immediate;
        entry.base_register_value = base_register_value;
        entry.effective_address = memory_opcode.is_memory_access
            ? effective_address : 0U;
        entry.next_pc = cpu_.next_pc();
        entry.cop0_status = cpu_.cop0_status();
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
