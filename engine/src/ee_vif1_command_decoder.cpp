#include "retroshelf/ee_vif1_command_decoder.hpp"

#include <algorithm>

namespace retroshelf {

namespace {
std::uint32_t load_u32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8U) |
           (static_cast<std::uint32_t>(p[2]) << 16U) |
           (static_cast<std::uint32_t>(p[3]) << 24U);
}
}

EeVif1CommandDecoder::EeVif1CommandDecoder(EeVif1Registers& registers,
                                           Vu1Memory& memory)
    : registers_(registers), memory_(memory) {}

void EeVif1CommandDecoder::set_error(const char* message) {
    last_error_ = message;
    error_code_ = 1U;
    registers_.set_status_flags(EeVif1Registers::StatEr1);
    registers_.set_command_status(0U);
}

const char* EeVif1CommandDecoder::last_error() const { return last_error_; }

void EeVif1CommandDecoder::reset() {
    pending_.clear();
    payload_bytes_ = 0;
    pending_opcode_ = 0;
    pending_num_ = pending_immediate_ = 0;
    unpack_address_ = unpack_remaining_ = 0;
    unpack_cycle_length_ = unpack_write_length_ = unpack_cycle_position_ = 0;
    unpack_format_ = unpack_payload_bytes_ = 0;
    unpack_components_ = unpack_component_bits_ = 0;
    unpack_unsigned_ = false;
    error_code_ = 0;
    last_error_ = "";
    registers_.set_command_status(0U);
}

bool EeVif1CommandDecoder::consume(const std::uint8_t* bytes, std::size_t size) {
    if (size != 0U && bytes == nullptr) {
        set_error("VIF1 input buffer is null");
        return false;
    }
    if (size > 1024U * 1024U || pending_.size() > 1024U * 1024U - size) {
        set_error("VIF1 command input exceeds bounded staging capacity");
        return false;
    }
    if (size != 0U) pending_.insert(pending_.end(), bytes, bytes + size);
    return process_available();
}

bool EeVif1CommandDecoder::process_available() {
    while (true) {
        if (payload_bytes_ != 0U) {
            if (pending_.size() < payload_bytes_) {
                registers_.set_command_status(1U);
                return true;
            }
            if (!consume_payload()) return false;
            pending_.erase(pending_.begin(), pending_.begin() +
                           static_cast<std::ptrdiff_t>(payload_bytes_));
            payload_bytes_ = 0;
            continue;
        }
        if (unpack_remaining_ != 0U) {
            if (pending_.size() < unpack_payload_bytes_) {
                registers_.set_command_status(3U);
                return true;
            }
            std::uint8_t vector[16]{};
            std::uint32_t components[4]{};
            if (unpack_format_ == 15U) {
                // V4-5 is a packed 5:5:5:1 colour value. Unlike the other
                // UNPACK families it always zero-extends to 8-bit channel
                // values and ignores STMOD/USN.
                const std::uint32_t packed =
                    static_cast<std::uint32_t>(pending_[0]) |
                    (static_cast<std::uint32_t>(pending_[1]) << 8U);
                components[0] = (packed & 0x001FU) << 3U;
                components[1] = (packed & 0x03E0U) >> 2U;
                components[2] = (packed & 0x7C00U) >> 7U;
                components[3] = (packed & 0x8000U) >> 8U;
            } else for (std::uint32_t component = 0; component < unpack_components_; ++component) {
                std::uint32_t raw = 0;
                const std::uint32_t bit_offset = component * unpack_component_bits_;
                for (std::uint32_t bit = 0; bit < unpack_component_bits_; ++bit) {
                    const std::uint32_t source_bit = bit_offset + bit;
                    raw |= static_cast<std::uint32_t>(
                        (pending_[source_bit / 8U] >> (source_bit & 7U)) & 1U) << bit;
                }
                if (!unpack_unsigned_ && unpack_component_bits_ < 32U &&
                    (raw & (1U << (unpack_component_bits_ - 1U))) != 0U)
                    raw |= (~0U << unpack_component_bits_);
                components[component] = raw;
            }
            if (unpack_components_ == 1U) {
                components[1] = components[2] = components[3] = components[0];
            } else if (unpack_components_ == 2U) {
                // PS2 V2 unpack writes the first two values twice. The upper
                // pair is documented as indeterminate; duplication matches
                // observed hardware compatibility behavior.
                components[2] = components[0];
                components[3] = components[1];
            }
            for (std::size_t lane = 0; lane < 4U; ++lane) {
                for (std::size_t byte = 0; byte < 4U; ++byte)
                    vector[lane * 4U + byte] =
                        static_cast<std::uint8_t>(components[lane] >> (byte * 8U));
            }
            // In skip mode, CL is greater than WL. Every source vector is
            // consumed, but only the first WL vectors in each CL-sized cycle
            // are written to consecutive destination vectors.
            if (unpack_cycle_position_ < unpack_write_length_) {
                if (!memory_.write_data(unpack_address_, vector, sizeof(vector))) {
                    set_error("VIF1 UNPACK exceeds VU1 data memory");
                    return false;
                }
                unpack_address_ += 16U;
            }
            ++unpack_cycle_position_;
            if (unpack_cycle_position_ >= unpack_cycle_length_)
                unpack_cycle_position_ = 0U;
            --unpack_remaining_;
            pending_.erase(pending_.begin(), pending_.begin() +
                           static_cast<std::ptrdiff_t>(unpack_payload_bytes_));
            registers_.set_command_status(unpack_remaining_ == 0U ? 0U : 3U);
            continue;
        }
        if (pending_.size() < 4U) {
            registers_.set_command_status(pending_.empty() ? 0U : 1U);
            return true;
        }
        const std::uint32_t code = load_u32(pending_.data());
        pending_.erase(pending_.begin(), pending_.begin() + 4);
        if (!execute_command(code)) return false;
    }
}

bool EeVif1CommandDecoder::consume_payload() {
    if (pending_opcode_ == 0x4AU) {
        if (!memory_.write_micro(pending_immediate_ * 8U, pending_.data(), payload_bytes_)) {
            set_error("VIF1 MPG upload exceeds VU1 micro memory");
            return false;
        }
        return true;
    }
    if (pending_opcode_ == 0x20U) {
        std::vector<std::uint8_t> data(pending_.begin(),
                                       pending_.begin() + 4);
        return registers_.write(EeVif1Registers::MaskOffset, data);
    }
    if (pending_opcode_ == 0x30U || pending_opcode_ == 0x31U) {
        const std::uint32_t base = pending_opcode_ == 0x30U
            ? EeVif1Registers::RowBaseOffset : EeVif1Registers::ColumnBaseOffset;
        for (std::size_t i = 0; i < 4U; ++i) {
            std::vector<std::uint8_t> word(pending_.begin() +
                static_cast<std::ptrdiff_t>(i * 4U), pending_.begin() +
                static_cast<std::ptrdiff_t>((i + 1U) * 4U));
            if (!registers_.write(base + static_cast<std::uint32_t>(i * 0x10U), word))
                return false;
        }
        return true;
    }
    set_error("VIF1 payload opcode is unsupported");
    return false;
}

bool EeVif1CommandDecoder::execute_command(std::uint32_t code) {
    const auto opcode = static_cast<std::uint8_t>(code >> 24U);
    const std::uint32_t num = (code >> 16U) & 0xFFU;
    const std::uint32_t immediate = code & 0xFFFFU;
    const std::uint32_t command = code & 0x7FFFFFFFU;
    std::vector<std::uint8_t> word(4);
    for (std::size_t i = 0; i < 4U; ++i)
        word[i] = static_cast<std::uint8_t>(immediate >> (i * 8U));

    registers_.set_command_status(2U);
    std::vector<std::uint8_t> code_word(4);
    for (std::size_t i = 0; i < 4U; ++i)
        code_word[i] = static_cast<std::uint8_t>(code >> (i * 8U));
    if (!registers_.write(EeVif1Registers::CodeOffset, code_word)) return false;
    if ((code & 0x80000000U) != 0U) {
        set_error("VIF1 interrupt commands require interrupt-controller integration");
        return false;
    }
    switch (opcode) {
    case 0x00: // NOP
        return true;
    case 0x01: { // STCYCL
        const std::uint32_t cycle_length = immediate & 0xFFU;
        const std::uint32_t write_length = (immediate >> 8U) & 0xFFU;
        if (cycle_length == 0U || write_length == 0U) {
            set_error("VIF1 STCYCL zero-length cycles are not implemented");
            return false;
        }
        return registers_.write(EeVif1Registers::CycleOffset, word);
    }
    case 0x02: { // OFFSET (VIF1)
        if (!registers_.write(EeVif1Registers::OfstOffset, word)) return false;
        registers_.clear_status_flags(EeVif1Registers::StatDbf);
        std::vector<std::uint8_t> base_word(4);
        const std::uint32_t tops = registers_.tops();
        for (std::size_t i = 0; i < 4U; ++i)
            base_word[i] = static_cast<std::uint8_t>(tops >> (i * 8U));
        return registers_.write(EeVif1Registers::BaseOffset, base_word);
    }
    case 0x03: return registers_.write(EeVif1Registers::BaseOffset, word);
    case 0x04: return registers_.write(EeVif1Registers::ItopOffset, word);
    case 0x05: return registers_.write(EeVif1Registers::ModeOffset, word);
    case 0x07:
        if (!registers_.write(EeVif1Registers::MarkOffset, word)) return false;
        registers_.set_status_flags(EeVif1Registers::StatMrk);
        return true;
    case 0x20: case 0x30: case 0x31:
        pending_opcode_ = opcode;
        payload_bytes_ = opcode == 0x20U ? 4U : 16U;
        registers_.set_command_status(1U);
        return true;
    case 0x4A: { // MPG: upload NUM * 8 bytes to VU1 micro memory.
        const std::uint32_t count = num == 0U ? 256U : num;
        const std::uint32_t destination = immediate * 8U;
        const std::uint32_t bytes = count * 8U;
        if (destination > Vu1Memory::MicroMemorySize ||
            bytes > Vu1Memory::MicroMemorySize - destination) {
            set_error("VIF1 MPG upload exceeds VU1 micro memory");
            return false;
        }
        pending_opcode_ = opcode;
        pending_num_ = count;
        pending_immediate_ = immediate;
        payload_bytes_ = bytes;
        registers_.set_command_status(1U);
        return true;
    }
    default:
        break;
    }

    if (opcode >= 0x60U && opcode <= 0x7FU) {
        const std::uint32_t format = opcode & 0x0FU;
        if ((opcode & 0x10U) != 0U) {
            set_error("VIF1 UNPACK write masks are not implemented yet");
            return false;
        }
        const std::uint32_t count = num == 0U ? 256U : num;
        if ((immediate & 0x8000U) != 0U) {
            const std::uint32_t address =
                ((immediate & 0x3FFU) + registers_.tops()) * 16U;
            if (address >= Vu1Memory::DataMemorySize) {
                set_error("VIF1 UNPACK TOPS address is outside VU1 data memory");
                return false;
            }
            unpack_address_ = address;
        } else {
            unpack_address_ = (immediate & 0x3FFU) * 16U;
        }
        static constexpr std::uint8_t component_counts[16] = {
            1, 1, 1, 0, 2, 2, 2, 0, 3, 3, 3, 0, 4, 4, 4, 0
        };
        static constexpr std::uint8_t component_widths[16] = {
            32, 16, 8, 0, 32, 16, 8, 0, 32, 16, 8, 0, 32, 16, 8, 0
        };
        unpack_components_ = component_counts[format];
        unpack_component_bits_ = component_widths[format];
        if (format == 15U) {
            unpack_components_ = 4U;
            unpack_component_bits_ = 5U;
        } else if (unpack_components_ == 0U) {
            set_error("VIF1 UNPACK format is reserved or unsupported");
            return false;
        }
        unpack_unsigned_ = (immediate & 0x4000U) != 0U;
        const std::uint32_t input_bits = format == 15U
            ? 16U : unpack_components_ * unpack_component_bits_;
        const std::uint32_t bytes_per_vector = format == 15U
            ? 2U : ((input_bits + 31U) / 32U) * 4U;
        std::vector<std::uint8_t> cycle_word;
        if (!registers_.read(EeVif1Registers::CycleOffset, 4U, cycle_word) ||
            cycle_word.size() != 4U) {
            set_error("VIF1 CYCLE register is unavailable");
            return false;
        }
        const std::uint32_t cycle = load_u32(cycle_word.data());
        const std::uint32_t cycle_length = cycle & 0xFFU;
        const std::uint32_t write_length = (cycle >> 8U) & 0xFFU;
        if (cycle_length == 0U || write_length == 0U) {
            set_error("VIF1 UNPACK requires nonzero CL and WL");
            return false;
        }
        if (cycle_length < write_length) {
            set_error("VIF1 UNPACK fill cycles (CL < WL) are not implemented yet");
            return false;
        }
        const std::uint32_t output_vectors =
            (count / cycle_length) * write_length +
            std::min(count % cycle_length, write_length);
        if (output_vectors > (Vu1Memory::DataMemorySize - unpack_address_) / 16U) {
            set_error("VIF1 UNPACK output range exceeds VU1 data memory");
            return false;
        }
        unpack_format_ = format;
        unpack_payload_bytes_ = bytes_per_vector;
        unpack_remaining_ = count;
        unpack_cycle_length_ = cycle_length;
        unpack_write_length_ = write_length;
        unpack_cycle_position_ = 0U;
        registers_.set_command_status(3U);
        return true;
    }

    (void)command;
    set_error("VIF1 command is not implemented by this decoder");
    return false;
}

} // namespace retroshelf
