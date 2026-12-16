#pragma once

#include "cpu.hpp"

#include <bitling_system.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace bitling {

namespace soc1 {

// CLINT at 0x4000a000: mtime low/high are +0/+4; mtimecmp low/high are
// +8/+0xc. mtime advances once per sample and timer pending is mip.MTIP.
inline constexpr std::uint32_t kClintBase = BITLING_CLINT_BASE;
inline constexpr std::uint32_t kMtimeLow = BITLING_CLINT_MTIME_LOW;
inline constexpr std::uint32_t kMtimeHigh = BITLING_CLINT_MTIME_HIGH;
inline constexpr std::uint32_t kMtimecmpLow = BITLING_CLINT_MTIMECMP_LOW;
inline constexpr std::uint32_t kMtimecmpHigh = BITLING_CLINT_MTIMECMP_HIGH;

// One-source PLIC registers share the CLINT block at offsets +0x100..+0x108.
// Source 1 is level-triggered; pending is read-only, enable is writable,
// claim is read and completion is written through the same register.
inline constexpr std::uint32_t kPlicPending = BITLING_PLIC_PENDING;
inline constexpr std::uint32_t kPlicEnable = BITLING_PLIC_ENABLE;
inline constexpr std::uint32_t kPlicClaimComplete =
    BITLING_PLIC_CLAIM_COMPLETE;
inline constexpr std::uint32_t kExternalSource = BITLING_PLIC_SOURCE_1;
inline constexpr std::uint32_t kExternalSourceBit =
    1u << kExternalSource;

// Block slot at 0x4000b000: LBA/CMD/STATUS/DATA are +0/+4/+8/+0xc.
// READ starts on CMD and finishes after 128 DATA reads; WRITE buffers 128
// DATA words, then commits atomically on CMD=WRITE. CMD=0 clears status and
// aborts a partial operation. FIFO words are little-endian.
inline constexpr std::uint32_t kBlockBase = BITLING_BLOCK_DEV_BASE;
inline constexpr std::uint32_t kBlockLba = BITLING_BLOCK_LBA;
inline constexpr std::uint32_t kBlockCommand = BITLING_BLOCK_COMMAND;
inline constexpr std::uint32_t kBlockStatus = BITLING_BLOCK_STATUS;
inline constexpr std::uint32_t kBlockData = BITLING_BLOCK_DATA;

inline constexpr std::uint32_t kBlockRead = BITLING_BLOCK_COMMAND_READ;
inline constexpr std::uint32_t kBlockWrite = BITLING_BLOCK_COMMAND_WRITE;
inline constexpr std::uint32_t kBlockBusy = BITLING_BLOCK_STATUS_BUSY;
inline constexpr std::uint32_t kBlockDone = BITLING_BLOCK_STATUS_DONE;
inline constexpr std::uint32_t kBlockError = BITLING_BLOCK_STATUS_ERROR;

inline constexpr std::uint32_t kMtip = BITLING_MIP_MTIP_BIT;
inline constexpr std::uint32_t kMeip = BITLING_MIP_MEIP_BIT;
inline constexpr std::size_t kSectorBytes = BITLING_BLOCK_SECTOR_BYTES;
inline constexpr std::size_t kSectorWords = BITLING_BLOCK_SECTOR_WORDS;
inline constexpr std::size_t kBlockImageBytes = 1024 * 1024;

} // namespace soc1

// Deterministic SOC1 CLINT, one-source PLIC, and in-memory block slot.
// tickSample() advances mtime by one 96-kHz sample; time() and
// pendingInterrupts() expose mtime and raw RISC-V mip bits.
// MTIME is sample-clock-driven and read-only; readAt()/pendingInterruptsAt()
// use a caller-supplied absolute sample timestamp.
// Block STATUS is BUSY while a transfer is staged, DONE on completion, or ERR
// for invalid commands, bounds, absent media, and invalid FIFO order.
class SocDevices final : public Mmio {
public:
    explicit SocDevices(bool blockSlotPresent = true);

    bool read(std::uint32_t addr, std::uint32_t& value) override;
    // Use the supplied absolute sample timestamp for MTIME reads only; other
    // addresses retain read() semantics, including any normal read side effect.
    bool readAt(std::uint32_t addr, std::uint32_t& value,
                std::uint64_t nowSamples);
    bool write(std::uint32_t addr, std::uint32_t value) override;
    std::uint32_t pendingInterrupts() const override;
    std::uint32_t pendingInterruptsAt(std::uint64_t nowSamples) const;
    std::uint64_t time() const override;

    void tickSample() noexcept;
    // Complete any pending disk operation once at the end of a desk quantum.
    void completeQuantum() noexcept;
    void setBlockSlotPresent(bool present) noexcept;
    void setExternalInterrupt(bool asserted) noexcept;

    // The fixed-size backing image starts zero-filled. It can be read/restored
    // while the physical slot is absent; restore requires exact size and clears
    // dirty state. Guest MMIO remains gated by slot presence.
    std::span<const std::uint8_t> blockImage() const noexcept;
    bool restoreBlockImage(std::span<const std::uint8_t> image) noexcept;
    bool blockDirty() const noexcept;
    void clearBlockDirty() noexcept;

private:
    enum class BlockOperation : std::uint8_t {
        None,
        ReadPending,
        ReadReady,
        WriteFill,
        WriteReady,
        WritePending,
    };

    void startBlockCommand(std::uint32_t command) noexcept;
    void failBlockOperation() noexcept;
    bool blockTransferActive() const noexcept;

    std::array<std::uint8_t, soc1::kBlockImageBytes> blockImage_{};
    std::array<std::uint8_t, soc1::kSectorBytes> sectorBuffer_{};
    std::uint64_t mtime_ = 0;
    std::uint64_t mtimecmp_ = UINT64_MAX;
    std::uint32_t plicEnable_ = 0;
    std::uint32_t blockLba_ = 0;
    std::uint32_t blockStatus_ = 0;
    std::size_t blockWordIndex_ = 0;
    BlockOperation blockOperation_ = BlockOperation::None;
    bool blockSlotPresent_ = true;
    bool blockDirty_ = false;
    bool externalAsserted_ = false;
    bool externalClaimed_ = false;
};

} // namespace bitling
