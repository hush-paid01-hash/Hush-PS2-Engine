#include "retroshelf/ee_execution_runner.hpp"
#include "retroshelf/system_bus.hpp"
#include "retroshelf/ee_interrupt_controller.hpp"
#include "retroshelf/ee_timer.hpp"

#include <cassert>
#include <cstdint>
#include <string>
#include <vector>

namespace {
class PendingDmacInterrupt final : public retroshelf::EeDmacInterruptSource {
public:
    bool int1_pending() const override { return true; }
};
} // namespace

int main() {
    retroshelf::EeExecutionRunner::Result not_started;
    assert(not_started.reason == retroshelf::EeExecutionRunner::StopReason::NotStarted);

    retroshelf::Ps2EeMemoryMap memory(64U * 1024U);
    retroshelf::Cpu cpu;
    std::string error;
    constexpr std::uint32_t start = 0x80001000U;

    // ADDIU t0, zero, 7; ADDIU t1, zero, 5; ADDU t2, t0, t1.
    assert(memory.write(start, 4, (0x09U << 26U) | (8U << 16U) | 7U, &error));
    assert(memory.write(start + 4U, 4, (0x09U << 26U) | (9U << 16U) | 5U, &error));
    assert(memory.write(start + 8U, 4, (8U << 21U) | (9U << 16U) | (10U << 11U) | 0x21U, &error));
    cpu.set_pc(start);

    retroshelf::EeExecutionRunner runner(cpu, memory);
    const auto first = runner.run(2);
    assert(first.instructions_executed == 2);
    assert(first.reason == retroshelf::EeExecutionRunner::StopReason::InstructionLimit);
    assert(cpu.reg(8) == 7 && cpu.reg(9) == 5);
    assert(cpu.reg(10) == 0);
    assert(cpu.pc() == start + 8U);
    assert(first.trace.size() == 2);
    assert(first.trace[0].pc == start && first.trace[0].fetched);
    assert(first.trace[0].instruction == ((0x09U << 26U) | (8U << 16U) | 7U));
    assert(first.trace[1].pc == start + 4U && first.trace[1].fetched);

    const auto second = runner.run(1);
    assert(second.instructions_executed == 1);
    assert(cpu.reg(10) == 12);
    assert(second.final_pc == start + 12U);
    assert(second.trace.size() == 1 && second.trace[0].pc == start + 8U);

    const auto zero = runner.run(0);
    assert(zero.instructions_executed == 0);
    assert(zero.reason == retroshelf::EeExecutionRunner::StopReason::NoInstructionsRequested);
    assert(!zero.message.empty());
    assert(zero.final_pc == cpu.pc());
    assert(zero.trace.empty());

    // The trace captures the exact unsupported instruction before the CPU traps.
    constexpr std::uint32_t unsupported = 0x3DU << 26U;
    assert(memory.write(start + 12U, 4, unsupported, &error));
    const auto stopped = runner.run(1);
    assert(stopped.instructions_executed == 0);
    assert(stopped.reason == retroshelf::EeExecutionRunner::StopReason::CpuExceptionOrUnsupportedInstruction);
    assert(stopped.final_pc == retroshelf::Cpu::GeneralExceptionVector);
    assert(!stopped.message.empty());
    assert(stopped.trace.size() == 1);
    assert(stopped.trace[0].pc == start + 12U);
    assert(stopped.trace[0].instruction == unsupported);
    assert(stopped.trace[0].fetched);

    constexpr std::uint32_t exception_vector = 0x80000180U;
    assert(memory.write(exception_vector, 4, (0x09U << 26U) | (11U << 16U) | 9U, &error));
    const auto handler = runner.run(1);
    assert(handler.instructions_executed == 1);
    assert(handler.reason == retroshelf::EeExecutionRunner::StopReason::InstructionLimit);
    assert(cpu.reg(11) == 9);
    assert(handler.final_pc == exception_vector + 4U);

    // A misaligned EE LQ fault must retain its decoded memory operand.
    // LQ t0, 4(t1) uses a 16-byte access at 0x304, which is misaligned.
    constexpr std::uint32_t lq_misaligned =
        (0x1EU << 26U) | (1U << 21U) | (8U << 16U) | 4U;
    assert(memory.write(start + 20U, 4U, lq_misaligned, &error));
    cpu.reset();
    cpu.set_reg(1U, 0x300U);
    cpu.set_pc(start + 20U);
    const auto lq_fault = runner.run(1U);
    assert(lq_fault.trace.size() == 1U);
    assert(lq_fault.trace[0].memory_access);
    assert(!lq_fault.trace[0].memory_store);
    assert(lq_fault.trace[0].memory_width == 16U);
    assert(lq_fault.trace[0].base_register == 1U);
    assert(lq_fault.trace[0].target_register == 8U);
    assert(lq_fault.trace[0].signed_immediate == 4);
    assert(lq_fault.trace[0].base_register_value == 0x300U);
    assert(lq_fault.trace[0].effective_address == 0x304U);
    assert(lq_fault.trace[0].exception_taken);
    assert(lq_fault.trace[0].bad_vaddr == 0x304U);
    assert(lq_fault.trace[0].exception_code == retroshelf::Cpu::ExcAddressErrorLoad);

    // A successful SQ still reports store direction and sign-extends a
    // negative immediate when calculating its effective address.
    constexpr std::uint32_t sq_negative_offset =
        (0x1FU << 26U) | (1U << 21U) | (8U << 16U) | 0xFFF0U;
    assert(memory.write(start + 24U, 4U, sq_negative_offset, &error));
    cpu.reset();
    cpu.set_reg(1U, 0x310U);
    cpu.set_reg(8U, 0x0123456789ABCDEFULL);
    cpu.set_reg_high(8U, 0xFEDCBA9876543210ULL);
    cpu.set_pc(start + 24U);
    const auto sq_trace = runner.run(1U);
    assert(sq_trace.trace.size() == 1U);
    assert(sq_trace.trace[0].memory_access);
    assert(sq_trace.trace[0].memory_store);
    assert(sq_trace.trace[0].memory_width == 16U);
    assert(sq_trace.trace[0].base_register == 1U);
    assert(sq_trace.trace[0].target_register == 8U);
    assert(sq_trace.trace[0].signed_immediate == -16);
    assert(sq_trace.trace[0].base_register_value == 0x310U);
    assert(sq_trace.trace[0].effective_address == 0x300U);
    assert(sq_trace.trace[0].instruction_completed);

    // Architected exceptions should enter their handler within the same
    // bounded run. Unsupported opcodes above remain diagnostic stop conditions.
    constexpr std::uint32_t syscall_instruction = 0x0000000CU;
    assert(memory.write(start + 16U, 4, syscall_instruction, &error));
    cpu.reset();
    cpu.set_pc(start + 16U);
    const auto syscall_handler = runner.run(2);
    assert(syscall_handler.instructions_executed == 2);
    assert(syscall_handler.reason == retroshelf::EeExecutionRunner::StopReason::InstructionLimit);
    assert(cpu.reg(11) == 9U);
    assert(syscall_handler.trace.size() == 2U);
    assert(syscall_handler.trace[0].pc == start + 16U && syscall_handler.trace[0].fetched);
    assert(syscall_handler.trace[0].instruction == syscall_instruction);
    assert(!syscall_handler.trace[0].delay_slot);
    assert(!syscall_handler.trace[0].instruction_completed);
    assert(syscall_handler.trace[0].exception_taken);
    assert(syscall_handler.trace[0].exception_code == retroshelf::Cpu::ExcSyscall);
    assert(!syscall_handler.trace[0].exception_in_delay_slot);
    assert(syscall_handler.trace[0].exception_epc == start + 16U);
    assert(syscall_handler.trace[0].next_pc == exception_vector + 4U);
    assert((syscall_handler.trace[0].cop0_status & retroshelf::Cpu::StatusExl) != 0U);
    assert(syscall_handler.trace[1].pc == exception_vector && syscall_handler.trace[1].fetched);
    assert(syscall_handler.final_pc == exception_vector + 4U);

    // An instruction-fetch fault should enter the mapped general exception
    // handler automatically, without requiring a second runner invocation.
    cpu.reset();
    cpu.set_pc(0x30000000U);
    const auto fetch_fault = runner.run(2);
    assert(fetch_fault.instructions_executed == 2);
    assert(fetch_fault.reason == retroshelf::EeExecutionRunner::StopReason::InstructionLimit);
    assert(fetch_fault.final_pc == exception_vector + 4U);
    assert(cpu.cop0_epc() == 0x30000000U);
    assert(cpu.cop0_bad_vaddr() == 0x30000000U);
    assert(cpu.reg(11) == 9U);
    assert(fetch_fault.trace.size() == 2U);
    assert(fetch_fault.trace[0].pc == 0x30000000U);
    assert(!fetch_fault.trace[0].fetched);
    assert(fetch_fault.trace[1].pc == exception_vector && fetch_fault.trace[1].fetched);

    // If the exception vector itself is unmapped, stop instead of repeatedly
    // faulting at the same vector until the instruction budget is exhausted.
    retroshelf::Ps2EeMemoryMap no_handler_memory(0x100U);
    retroshelf::Cpu no_handler_cpu;
    no_handler_cpu.set_pc(0x30000000U);
    retroshelf::EeExecutionRunner no_handler_runner(no_handler_cpu, no_handler_memory);
    const auto unhandled_fetch_fault = no_handler_runner.run(3);
    assert(unhandled_fetch_fault.reason == retroshelf::EeExecutionRunner::StopReason::InvalidInstructionFetch);
    assert(unhandled_fetch_fault.final_pc == retroshelf::Cpu::GeneralExceptionVector);
    assert(unhandled_fetch_fault.trace.size() == 2U);
    assert(!unhandled_fetch_fault.trace[0].fetched);
    assert(!unhandled_fetch_fault.trace[1].fetched);

    // A recoverable exception handler can adjust EPC, execute ERET, and resume
    // the interrupted stream in one bounded run.
    retroshelf::Ps2EeMemoryMap return_memory(64U * 1024U);
    retroshelf::Cpu return_cpu;
    constexpr std::uint32_t return_start = 0x00001000U;
    constexpr std::uint32_t return_vector = 0x80000180U;
    constexpr std::uint32_t return_syscall = 0x0000000CU;
    constexpr std::uint32_t mfc0_k0_epc = (0x10U << 26U) | (14U << 11U) | (26U << 16U);
    constexpr std::uint32_t addiu_k0_k0_4 = (0x09U << 26U) | (26U << 21U) | (26U << 16U) | 4U;
    constexpr std::uint32_t mtc0_k0_epc = (0x10U << 26U) | (0x04U << 21U) | (26U << 16U) | (14U << 11U);
    constexpr std::uint32_t eret_instruction = (0x10U << 26U) | (0x10U << 21U) | 0x18U;
    constexpr std::uint32_t resume_marker = (0x09U << 26U) | (12U << 16U) | 42U;
    assert(return_memory.write(return_start, 4, return_syscall, &error));
    assert(return_memory.write(return_start + 4U, 4, resume_marker, &error));
    assert(return_memory.write(return_vector, 4, mfc0_k0_epc, &error));
    assert(return_memory.write(return_vector + 4U, 4, addiu_k0_k0_4, &error));
    assert(return_memory.write(return_vector + 8U, 4, mtc0_k0_epc, &error));
    assert(return_memory.write(return_vector + 12U, 4, eret_instruction, &error));
    return_cpu.set_pc(return_start);
    retroshelf::EeExecutionRunner return_runner(return_cpu, return_memory);
    const auto returned = return_runner.run(6U);
    assert(returned.instructions_executed == 6U);
    assert(returned.reason == retroshelf::EeExecutionRunner::StopReason::InstructionLimit);
    assert(return_cpu.reg(12U) == 42U);
    assert((return_cpu.cop0_status() & retroshelf::Cpu::StatusExl) == 0U);
    assert(returned.trace.size() == 6U);
    assert(returned.trace[0].pc == return_start && returned.trace[0].instruction == return_syscall);
    assert(returned.trace[1].pc == return_vector && returned.trace[1].instruction == mfc0_k0_epc);
    assert(returned.trace[4].pc == return_vector + 12U && returned.trace[4].instruction == eret_instruction);
    assert(returned.trace[5].pc == return_start + 4U && returned.trace[5].instruction == resume_marker);
    assert(returned.final_pc == return_start + 8U);

    // BIOS reset starts with BEV enabled. An architected exception must
    // dispatch to the ROM bootstrap vector and the runner must continue there.
    retroshelf::Ps2EeMemoryMap bios_exception_memory(64U * 1024U);
    std::vector<std::uint8_t> bios_exception_image(0x384U, 0U);
    constexpr std::uint32_t bios_syscall = 0x0000000CU;
    constexpr std::uint32_t bios_handler_addiu =
        (0x09U << 26U) | (13U << 16U) | 77U;
    for (unsigned i = 0; i < 4U; ++i) {
        bios_exception_image[i] = static_cast<std::uint8_t>(bios_syscall >> (i * 8U));
        bios_exception_image[0x380U + i] =
            static_cast<std::uint8_t>(bios_handler_addiu >> (i * 8U));
    }
    assert(bios_exception_memory.load_bios_image(bios_exception_image, &error));
    retroshelf::Cpu bios_exception_cpu;
    retroshelf::EeExecutionRunner bios_exception_runner(
        bios_exception_cpu, bios_exception_memory);
    const auto bios_exception_run = bios_exception_runner.run_from_bios_reset_vector(2U);
    assert(bios_exception_run.instructions_executed == 2U);
    assert(bios_exception_run.reason ==
           retroshelf::EeExecutionRunner::StopReason::InstructionLimit);
    assert((bios_exception_cpu.cop0_status() & retroshelf::Cpu::StatusBev) != 0U);
    assert(bios_exception_cpu.reg(13U) == 77U);
    assert(bios_exception_run.trace.size() == 2U);
    assert(bios_exception_run.trace[0].exception_taken);
    assert(bios_exception_run.trace[0].next_pc ==
           retroshelf::Cpu::BootstrapGeneralExceptionVector + 4U);
    assert(bios_exception_run.trace[1].pc ==
           retroshelf::Cpu::BootstrapGeneralExceptionVector);

    // Trace storage is bounded even when the execution budget is large.
    // Replace the unsupported instruction with a NOP so the run can continue.
    assert(memory.write(start + 12U, 4, 0U, &error));
    cpu.set_pc(start);
    const auto bounded = runner.run(retroshelf::EeExecutionRunner::TraceCapacity + 1U);
    assert(bounded.trace.size() == retroshelf::EeExecutionRunner::TraceCapacity);
    assert(bounded.tail_trace.size() == retroshelf::EeExecutionRunner::TraceCapacity);

    // Long runs retain both the initial and final bounded trace windows.
    constexpr std::uint32_t tail_start = 0x80004000U;
    constexpr std::size_t tail_budget = retroshelf::EeExecutionRunner::TraceCapacity + 44U;
    for (std::size_t i = 0; i < tail_budget; ++i)
        assert(memory.write(tail_start + static_cast<std::uint32_t>(i * 4U), 4, 0U, &error));
    cpu.reset();
    cpu.set_pc(tail_start);
    const auto tail_window = runner.run(tail_budget);
    assert(tail_window.instructions_executed == tail_budget);
    assert(tail_window.trace.size() == retroshelf::EeExecutionRunner::TraceCapacity);
    assert(tail_window.tail_trace.size() == retroshelf::EeExecutionRunner::TraceCapacity);
    assert(tail_window.trace.front().pc == tail_start);
    assert(tail_window.tail_trace.front().pc ==
           tail_start + static_cast<std::uint32_t>(44U * 4U));
    assert(tail_window.tail_trace.back().pc ==
           tail_start + static_cast<std::uint32_t>((tail_budget - 1U) * 4U));

    // A branch in a branch delay slot currently fails without entering the
    // exception vector. Report this as an execution error, not a fetch fault.
    cpu.reset();
    cpu.set_pc(start);
    constexpr std::uint32_t beq_zero_zero_one = (0x04U << 26U) | 1U;
    assert(memory.write(start, 4, beq_zero_zero_one, &error));
    assert(memory.write(start + 4U, 4, beq_zero_zero_one, &error));
    const auto branch = runner.run(1);
    assert(branch.instructions_executed == 1);
    const auto delay_slot_branch = runner.run(1);
    assert(delay_slot_branch.instructions_executed == 0);
    assert(delay_slot_branch.reason == retroshelf::EeExecutionRunner::StopReason::ExecutionError);
    assert(delay_slot_branch.final_pc == start + 4U);
    assert(delay_slot_branch.message.find("delay slot") != std::string::npos);
    assert(delay_slot_branch.trace.size() == 1 && delay_slot_branch.trace[0].fetched);


    // An exception in a branch delay slot must be visible in the trace,
    // including Cause.BD and EPC pointing back to the branch instruction.
    cpu.reset();
    cpu.set_pc(start);
    constexpr std::uint32_t delay_slot_syscall = 0x0000000CU;
    assert(memory.write(start, 4, beq_zero_zero_one, &error));
    assert(memory.write(start + 4U, 4, delay_slot_syscall, &error));
    const auto delay_slot_exception = runner.run(2U);
    assert(delay_slot_exception.instructions_executed == 2U);
    assert(delay_slot_exception.trace.size() == 2U);
    assert(delay_slot_exception.trace[1].pc == start + 4U);
    assert(delay_slot_exception.trace[1].delay_slot);
    assert(delay_slot_exception.trace[1].exception_taken);
    assert(delay_slot_exception.trace[1].exception_code == retroshelf::Cpu::ExcSyscall);
    assert(delay_slot_exception.trace[1].exception_in_delay_slot);
    assert(delay_slot_exception.trace[1].exception_epc == start);
    assert((cpu.cop0_cause() & retroshelf::Cpu::CauseBd) != 0U);

    // Exercise the complete runner + memory-map path from the real EE BIOS
    // reset-vector alias, rather than testing BIOS reads only through Cpu.
    retroshelf::Ps2EeMemoryMap bios_memory(64U * 1024U);
    std::vector<std::uint8_t> bios_image(8U, 0U);
    constexpr std::uint32_t bios_addiu_t0 = (0x09U << 26U) | (8U << 16U) | 7U;
    constexpr std::uint32_t bios_addiu_t1 = (0x09U << 26U) | (9U << 16U) | 5U;
    for (unsigned i = 0; i < 4U; ++i) {
        bios_image[i] = static_cast<std::uint8_t>(bios_addiu_t0 >> (i * 8U));
        bios_image[4U + i] = static_cast<std::uint8_t>(bios_addiu_t1 >> (i * 8U));
    }
    assert(bios_memory.load_bios_image(bios_image, &error));
    retroshelf::Cpu bios_cpu;
    bios_cpu.set_reg(10U, 0xDEADBEEFU); // the BIOS entry helper must start from reset CPU state
    bios_cpu.set_pc(0x80001000U);
    retroshelf::EeExecutionRunner bios_runner(bios_cpu, bios_memory);
    const auto bios_run = bios_runner.run_from_bios_reset_vector(2);
    assert(bios_run.instructions_executed == 2);
    assert(bios_run.reason == retroshelf::EeExecutionRunner::StopReason::InstructionLimit);
    assert(bios_cpu.reg(8) == 7U && bios_cpu.reg(9) == 5U);
    assert(bios_cpu.reg(10U) == 0U); // stale state was cleared before BIOS execution
    assert(bios_run.trace.size() == 2U);
    assert(bios_run.trace[0].pc == 0xBFC00000U && bios_run.trace[0].fetched);
    assert(bios_run.trace[1].pc == 0xBFC00004U && bios_run.trace[1].fetched);
    assert(bios_run.final_pc == 0xBFC00008U);

    // The BIOS mapping must stay read-only even when accessed through KSEG1.
    assert(!bios_memory.write(0xBFC00000U, 4, 0U, &error));
    assert(!error.empty());


    // The BIOS runner's device path must route CPU MMIO stores through the
    // mapped timer block, advance it, and forward timer IRQs into EE INTC.
    retroshelf::Ps2EeMemoryMap device_memory(64U * 1024U);
    retroshelf::Cpu device_cpu;
    retroshelf::SystemBus device_bus(device_memory);
    auto device_intc = std::make_shared<retroshelf::EeInterruptController>();
    auto device_timers = std::make_shared<retroshelf::EeTimerBlock>();
    assert(device_bus.map_mmio(retroshelf::EeTimerBlock::RegisterBase,
                               retroshelf::EeTimerBlock::RegisterSize,
                               device_timers, &error));
    assert(device_bus.map_mmio(retroshelf::EeInterruptController::RegisterBase,
                               retroshelf::EeInterruptController::RegisterSize,
                               device_intc, &error));
    constexpr std::uint32_t device_start = 0x80002000U;
    constexpr std::uint32_t lui_t0_timer = (0x0FU << 26U) | (8U << 16U) | 0x1000U;
    constexpr std::uint32_t addiu_t1_enable = (0x09U << 26U) | (9U << 16U) |
                                               retroshelf::EeTimerBlock::ModeCountEnable;
    constexpr std::uint32_t sw_t1_mode = (0x2BU << 26U) | (8U << 21U) |
                                          (9U << 16U) | retroshelf::EeTimerBlock::ModeOffset;
    constexpr std::uint32_t addiu_t1_count = (0x09U << 26U) | (9U << 16U) | 128U;
    constexpr std::uint32_t sw_t1_count = (0x2BU << 26U) | (8U << 21U) |
                                           (9U << 16U) | retroshelf::EeTimerBlock::CountOffset;
    assert(device_memory.write(device_start, 4, lui_t0_timer, &error));
    assert(device_memory.write(device_start + 4U, 4, addiu_t1_enable, &error));
    assert(device_memory.write(device_start + 8U, 4, sw_t1_mode, &error));
    assert(device_memory.write(device_start + 12U, 4, addiu_t1_count, &error));
    assert(device_memory.write(device_start + 16U, 4, sw_t1_count, &error));
    device_cpu.set_pc(device_start);
    retroshelf::EeExecutionRunner device_runner(device_cpu, device_memory,
                                                 device_bus, *device_intc,
                                                 *device_timers);
    const auto device_run = device_runner.run(5U);
    assert(device_run.instructions_executed == 5U);
    assert(device_timers->count(0U) == 129U); // MMIO count write, then one timer tick.
    const std::uint32_t compare_value = 130U;
    std::vector<std::uint8_t> compare_bytes(4U);
    for (unsigned i = 0; i < 4U; ++i)
        compare_bytes[i] = static_cast<std::uint8_t>(compare_value >> (i * 8U));
    assert(device_timers->write(retroshelf::EeTimerBlock::CompareOffset,
                                compare_bytes, &error));
    const std::uint32_t compare_enable = retroshelf::EeTimerBlock::ModeCountEnable |
                                         retroshelf::EeTimerBlock::ModeCompareEnable;
    std::vector<std::uint8_t> mode_bytes(4U);
    for (unsigned i = 0; i < 4U; ++i)
        mode_bytes[i] = static_cast<std::uint8_t>(compare_enable >> (i * 8U));
    assert(device_timers->write(retroshelf::EeTimerBlock::ModeOffset,
                                mode_bytes, &error));
    const auto timer_irq_run = device_runner.run(1U);
    assert(timer_irq_run.instructions_executed == 1U);
    assert((device_timers->pending_interrupts() & 1U) != 0U);
    assert((device_intc->status() & (1U << 9U)) != 0U);


    // End-to-end timer IRQ delivery: timer compare -> INTC status/mask ->
    // CPU Cause.IP -> COP0 Status mask -> general exception vector.
    retroshelf::Ps2EeMemoryMap irq_memory(64U * 1024U);
    retroshelf::Cpu irq_cpu;
    retroshelf::SystemBus irq_bus(irq_memory);
    auto irq_intc = std::make_shared<retroshelf::EeInterruptController>();
    auto irq_timers = std::make_shared<retroshelf::EeTimerBlock>();
    assert(irq_bus.map_mmio(retroshelf::EeTimerBlock::RegisterBase,
                            retroshelf::EeTimerBlock::RegisterSize,
                            irq_timers, &error));
    assert(irq_bus.map_mmio(retroshelf::EeInterruptController::RegisterBase,
                            retroshelf::EeInterruptController::RegisterSize,
                            irq_intc, &error));
    constexpr std::uint32_t irq_start = 0x80003000U;
    const std::uint32_t irq_program[] = {
        (0x0FU << 26U) | (8U << 16U) | 0x1000U,             // LUI t0, timer base
        (0x09U << 26U) | (9U << 16U) | 1U,                  // ADDIU t1, zero, 1
        (0x2BU << 26U) | (8U << 21U) | (9U << 16U) | 0x20U,// SW t1, COMP
        (0x09U << 26U) | (9U << 16U) | 0x180U,             // COUNT + COMP IRQ enable
        (0x2BU << 26U) | (8U << 21U) | (9U << 16U) | 0x10U,// SW t1, MODE
        (0x0FU << 26U) | (11U << 16U) | 0x1000U,           // LUI t3, INTC segment
        (0x0DU << 26U) | (11U << 21U) | (11U << 16U) | 0xF010U, // INTC_MASK
        (0x09U << 26U) | (12U << 16U) | 0x0200U,           // INTC line 9 mask
        (0x2BU << 26U) | (11U << 21U) | (12U << 16U),      // SW t4, INTC_MASK
        (0x09U << 26U) | (10U << 16U) | 0x0401U,           // IE + IM10
        (0x10U << 26U) | (0x04U << 21U) | (10U << 16U) | (12U << 11U), // MTC0 Status
        (0x09U << 26U) | (17U << 16U) | 77U                // interrupted marker
    };
    for (std::size_t i = 0; i < sizeof(irq_program) / sizeof(irq_program[0]); ++i)
        assert(irq_memory.write(irq_start + static_cast<std::uint32_t>(i * 4U),
                                4U, irq_program[i], &error));
    assert(irq_memory.write(exception_vector, 4,
                            (0x09U << 26U) | (11U << 16U) | 99U, &error));
    irq_cpu.set_pc(irq_start);
    retroshelf::EeExecutionRunner irq_runner(irq_cpu, irq_memory, irq_bus,
                                              *irq_intc, *irq_timers);
    const auto irq_run = irq_runner.run(13U);
    assert(irq_run.instructions_executed == 13U);
    assert((irq_intc->status() & (1U << 9U)) != 0U);
    assert(irq_run.trace.size() == 13U);
    assert(irq_run.trace[11].pc == irq_start + 44U);
    assert(irq_run.trace[11].exception_taken);
    assert(irq_run.trace[11].exception_code == 0U);
    assert(irq_run.trace[11].exception_epc == irq_start + 44U);
    assert(irq_run.trace[12].pc == exception_vector);
    assert(irq_cpu.reg(11U) == 99U); // handler ran
    assert(irq_cpu.reg(17U) == 0U); // interrupted instruction did not run

    // DMAC INT1 is independently accepted through Cause.IP2 / Status.IM11.
    retroshelf::Ps2EeMemoryMap dmac_irq_memory(64U * 1024U);
    retroshelf::Cpu dmac_irq_cpu;
    retroshelf::SystemBus dmac_irq_bus(dmac_irq_memory);
    PendingDmacInterrupt pending_dmac;
    constexpr std::uint32_t dmac_irq_start = 0x80004000U;
    const std::uint32_t dmac_irq_program[] = {
        (0x09U << 26U) | (8U << 16U) | 0x0801U, // IE + IM11 (DMAC INT1)
        (0x10U << 26U) | (0x04U << 21U) | (8U << 16U) | (12U << 11U), // MTC0 Status
        (0x09U << 26U) | (17U << 16U) | 77U // Must be interrupted before this instruction
    };
    for (std::size_t i = 0; i < sizeof(dmac_irq_program) / sizeof(dmac_irq_program[0]); ++i)
        assert(dmac_irq_memory.write(dmac_irq_start + static_cast<std::uint32_t>(i * 4U),
                                     4U, dmac_irq_program[i], &error));
    assert(dmac_irq_memory.write(exception_vector, 4,
        (0x09U << 26U) | (11U << 16U) | 99U, &error));
    dmac_irq_cpu.set_pc(dmac_irq_start);
    retroshelf::EeExecutionRunner dmac_irq_runner(
        dmac_irq_cpu, dmac_irq_memory, dmac_irq_bus, pending_dmac);
    const auto dmac_irq_run = dmac_irq_runner.run(4U);
    assert(dmac_irq_run.instructions_executed == 4U);
    assert(dmac_irq_run.trace.size() == 4U);
    assert(dmac_irq_run.trace[2].pc == dmac_irq_start + 8U);
    assert(dmac_irq_run.trace[2].exception_taken);
    assert(dmac_irq_run.trace[2].exception_code == 0U);
    assert(dmac_irq_run.trace[2].exception_epc == dmac_irq_start + 8U);
    assert((dmac_irq_cpu.cop0_cause() & retroshelf::Cpu::CauseDmacInterruptPending) != 0U);
    assert(dmac_irq_run.trace[3].pc == exception_vector);
    assert(dmac_irq_cpu.reg(11U) == 99U); // DMAC interrupt handler executed
    assert(dmac_irq_cpu.reg(17U) == 0U); // interrupted instruction did not run

    return 0;
}
