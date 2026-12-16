#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

namespace bitling {

enum class Chip { M0, DSP1 };

class Mmio {
public:
    virtual ~Mmio() = default;
    virtual bool read(std::uint32_t addr, std::uint32_t& value) = 0;
    virtual bool write(std::uint32_t addr, std::uint32_t value) = 0;
};

class Cpu {
public:
    explicit Cpu(Chip chip);
    ~Cpu();
    Cpu(Cpu&&) noexcept;
    Cpu& operator=(Cpu&&) noexcept;
    Cpu(const Cpu&) = delete;
    Cpu& operator=(const Cpu&) = delete;

    // Accepts a non-empty raw image or an ELF32 little-endian RISC-V executable.
    // Loading also resets the CPU and restores ELF-initialized RAM.
    void flash(std::span<const std::uint8_t> image);
    void reset();
    void run(std::uint32_t cycles, Mmio& io);

    std::uint64_t cycles() const;
    std::uint32_t pc() const;
    // The most recent synchronous trap cause (mcause), if one has occurred
    // since reset. It remains set until the next reset.
    std::optional<std::uint32_t> fault() const;

    std::uint32_t reg(std::size_t index) const;
    std::uint32_t freg(std::size_t index) const;
    std::uint32_t csr(std::uint16_t address) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace bitling
