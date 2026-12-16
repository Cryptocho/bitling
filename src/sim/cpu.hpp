#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

namespace bitling {

enum class Chip { M0, DSP1, SOC1 };

class Mmio {
public:
    virtual ~Mmio() = default;
    virtual bool read(std::uint32_t addr, std::uint32_t& value) = 0;
    virtual bool write(std::uint32_t addr, std::uint32_t value) = 0;
    // Raw architectural mip bits asserted by CLINT/PLIC-like devices.
    virtual std::uint32_t pendingInterrupts() const { return 0; }
    // Deterministic CLINT mtime unit used by the time/timeh CSRs.
    virtual std::uint64_t time() const { return 0; }
};

struct DebugBreakpoint {
    enum class Kind : std::uint8_t { Software, Hardware };

    Kind kind = Kind::Software;
    std::uint32_t address = 0;
    std::uint32_t length = 0;

    friend bool operator==(const DebugBreakpoint&, const DebugBreakpoint&) = default;
};

class Cpu {
public:
    explicit Cpu(Chip chip);
    Cpu(Chip chip, std::size_t socRamBytes);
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

    // GDB's 32-bit register order: x0..x31,pc, then on DSP1
    // f0..f31,fflags,frm,fcsr. fcsr aliases (frm << 5) | fflags.
    std::size_t debugRegisterCount() const noexcept;
    bool readDebugRegisters(std::span<std::uint32_t> registers) const;
    bool writeDebugRegisters(std::span<const std::uint32_t> registers);

    // Physical debug accesses have no MMIO side effects. Flash and SRAM are
    // readable; only SRAM is writable. A request must fit in one mapped region.
    bool readDebugMemory(std::uint32_t address, std::span<std::uint8_t> bytes) const;
    bool writeDebugMemory(std::uint32_t address, std::span<const std::uint8_t> bytes);

    // Software and hardware breakpoints share an exact-PC simulator comparator.
    // run() stops before a matching instruction. A following run() skips that
    // PC once so the scheduler can resume; debugStep() executes one attempt and
    // leaves scheduler-owned halt state unchanged.
    bool addDebugBreakpoint(DebugBreakpoint breakpoint);
    bool removeDebugBreakpoint(DebugBreakpoint breakpoint);
    void clearDebugBreakpoints();
    std::optional<DebugBreakpoint> debugBreakpointHit() const;
    void debugStep(Mmio& io);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace bitling
