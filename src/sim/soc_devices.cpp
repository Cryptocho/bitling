#include "soc_devices.hpp"

namespace bitling {

namespace {

constexpr std::size_t kWordsPerSector = soc1::kSectorWords;
}

SocDevices::SocDevices(bool blockSlotPresent)
    : blockSlotPresent_(blockSlotPresent) {}

bool SocDevices::read(std::uint32_t addr, std::uint32_t& value) {
    switch (addr) {
    case soc1::kMtimeLow:
        value = static_cast<std::uint32_t>(mtime_);
        return true;
    case soc1::kMtimeHigh:
        value = static_cast<std::uint32_t>(mtime_ >> 32);
        return true;
    case soc1::kMtimecmpLow:
        value = static_cast<std::uint32_t>(mtimecmp_);
        return true;
    case soc1::kMtimecmpHigh:
        value = static_cast<std::uint32_t>(mtimecmp_ >> 32);
        return true;
    case soc1::kPlicPending:
        value = externalAsserted_ && !externalClaimed_
                    ? soc1::kExternalSourceBit
                    : 0;
        return true;
    case soc1::kPlicEnable:
        value = plicEnable_;
        return true;
    case soc1::kPlicClaimComplete:
        value = (externalAsserted_ && !externalClaimed_ &&
                 (plicEnable_ & soc1::kExternalSourceBit) != 0)
                    ? soc1::kExternalSource
                    : 0;
        if (value != 0) {
            externalClaimed_ = true;
        }
        return true;
    case soc1::kBlockLba:
        value = blockLba_;
        return true;
    case soc1::kBlockCommand:
        value = 0;
        return true;
    case soc1::kBlockStatus:
        value = blockStatus_;
        return true;
    case soc1::kBlockData:
        if (blockOperation_ == BlockOperation::ReadPending) {
            value = 0;
            return true;
        }
        if (blockOperation_ != BlockOperation::ReadReady ||
            blockWordIndex_ >= kWordsPerSector) {
            failBlockOperation();
            value = 0;
            return true;
        }
        {
            const std::size_t offset = blockWordIndex_ * sizeof(std::uint32_t);
            value = static_cast<std::uint32_t>(sectorBuffer_[offset]) |
                    (static_cast<std::uint32_t>(sectorBuffer_[offset + 1]) << 8) |
                    (static_cast<std::uint32_t>(sectorBuffer_[offset + 2]) << 16) |
                    (static_cast<std::uint32_t>(sectorBuffer_[offset + 3]) << 24);
        }
        ++blockWordIndex_;
        if (blockWordIndex_ == kWordsPerSector) {
            blockOperation_ = BlockOperation::None;
        }
        return true;
    default:
        return false;
    }
}

bool SocDevices::readAt(std::uint32_t addr, std::uint32_t& value,
                        std::uint64_t nowSamples) {
    switch (addr) {
    case soc1::kMtimeLow:
        value = static_cast<std::uint32_t>(nowSamples);
        return true;
    case soc1::kMtimeHigh:
        value = static_cast<std::uint32_t>(nowSamples >> 32);
        return true;
    default:
        return read(addr, value);
    }
}

bool SocDevices::write(std::uint32_t addr, std::uint32_t value) {
    switch (addr) {
    case soc1::kMtimeLow:
    case soc1::kMtimeHigh:
        return false;
    case soc1::kMtimecmpLow:
        mtimecmp_ = (mtimecmp_ & 0xffffffff00000000ULL) | value;
        return true;
    case soc1::kMtimecmpHigh:
        mtimecmp_ = (mtimecmp_ & 0x00000000ffffffffULL) |
                    (static_cast<std::uint64_t>(value) << 32);
        return true;
    case soc1::kPlicPending:
        return true;
    case soc1::kPlicEnable:
        plicEnable_ = value & soc1::kExternalSourceBit;
        return true;
    case soc1::kPlicClaimComplete:
        if (value == soc1::kExternalSource && externalClaimed_) {
            externalClaimed_ = false;
        }
        return true;
    case soc1::kBlockLba:
        if (blockTransferActive()) {
            failBlockOperation();
        } else {
            blockLba_ = value;
        }
        return true;
    case soc1::kBlockCommand:
        startBlockCommand(value);
        return true;
    case soc1::kBlockStatus:
        return true;
    case soc1::kBlockData:
        if (blockStatus_ == soc1::kBlockError) {
            return true;
        }
        if (blockOperation_ == BlockOperation::None) {
            const std::size_t offset =
                static_cast<std::size_t>(blockLba_) * soc1::kSectorBytes;
            if (!blockSlotPresent_ || offset > blockImage_.size() ||
                soc1::kSectorBytes > blockImage_.size() - offset) {
                failBlockOperation();
                return true;
            }
            blockOperation_ = BlockOperation::WriteFill;
            blockWordIndex_ = 0;
            blockStatus_ = soc1::kBlockBusy;
        }
        if (blockOperation_ != BlockOperation::WriteFill ||
            blockWordIndex_ >= kWordsPerSector) {
            failBlockOperation();
            return true;
        }
        {
            const std::size_t offset = blockWordIndex_ * sizeof(std::uint32_t);
            sectorBuffer_[offset] = static_cast<std::uint8_t>(value);
            sectorBuffer_[offset + 1] = static_cast<std::uint8_t>(value >> 8);
            sectorBuffer_[offset + 2] = static_cast<std::uint8_t>(value >> 16);
            sectorBuffer_[offset + 3] = static_cast<std::uint8_t>(value >> 24);
        }
        ++blockWordIndex_;
        if (blockWordIndex_ == kWordsPerSector) {
            blockOperation_ = BlockOperation::WriteReady;
        }
        return true;
    default:
        return false;
    }
}

std::uint32_t SocDevices::pendingInterrupts() const {
    return pendingInterruptsAt(mtime_);
}

std::uint32_t SocDevices::pendingInterruptsAt(
    std::uint64_t nowSamples) const {
    std::uint32_t pending = nowSamples >= mtimecmp_ ? soc1::kMtip : 0;
    if (externalAsserted_ && !externalClaimed_ &&
        (plicEnable_ & soc1::kExternalSourceBit) != 0) {
        pending |= soc1::kMeip;
    }
    return pending;
}

std::uint64_t SocDevices::time() const {
    return mtime_;
}

void SocDevices::tickSample() noexcept {
    ++mtime_;
}

void SocDevices::completeQuantum() noexcept {
    if (blockOperation_ == BlockOperation::ReadPending) {
        if (!blockSlotPresent_) {
            failBlockOperation();
            return;
        }
        const std::size_t offset =
            static_cast<std::size_t>(blockLba_) * soc1::kSectorBytes;
        for (std::size_t i = 0; i < soc1::kSectorBytes; ++i) {
            sectorBuffer_[i] = blockImage_[offset + i];
        }
        blockOperation_ = BlockOperation::ReadReady;
        blockWordIndex_ = 0;
        blockStatus_ = soc1::kBlockDone;
        return;
    }
    if (blockOperation_ == BlockOperation::WritePending) {
        if (!blockSlotPresent_) {
            failBlockOperation();
            return;
        }
        const std::size_t offset =
            static_cast<std::size_t>(blockLba_) * soc1::kSectorBytes;
        for (std::size_t i = 0; i < soc1::kSectorBytes; ++i) {
            blockImage_[offset + i] = sectorBuffer_[i];
        }
        blockDirty_ = true;
        blockOperation_ = BlockOperation::None;
        blockWordIndex_ = 0;
        blockStatus_ = soc1::kBlockDone;
    }
}

void SocDevices::setBlockSlotPresent(bool present) noexcept {
    if (blockSlotPresent_ == present) {
        return;
    }
    blockSlotPresent_ = present;
    if (!present && blockTransferActive()) {
        failBlockOperation();
    }
}

void SocDevices::setExternalInterrupt(bool asserted) noexcept {
    externalAsserted_ = asserted;
    if (!asserted && externalClaimed_) {
        externalClaimed_ = false;
    }
}

std::span<const std::uint8_t> SocDevices::blockImage() const noexcept {
    return blockImage_;
}

bool SocDevices::restoreBlockImage(
    std::span<const std::uint8_t> image) noexcept {
    if (blockTransferActive() || image.size() != blockImage_.size()) {
        return false;
    }
    for (std::size_t i = 0; i < blockImage_.size(); ++i) {
        blockImage_[i] = image[i];
    }
    blockDirty_ = false;
    return true;
}

bool SocDevices::blockDirty() const noexcept {
    return blockDirty_;
}

void SocDevices::clearBlockDirty() noexcept {
    blockDirty_ = false;
}

void SocDevices::startBlockCommand(std::uint32_t command) noexcept {
    if (command == 0) {
        blockOperation_ = BlockOperation::None;
        blockWordIndex_ = 0;
        blockStatus_ = 0;
        return;
    }
    if (blockStatus_ == soc1::kBlockError) {
        return;
    }
    if (command == soc1::kBlockWrite &&
        blockOperation_ == BlockOperation::WriteReady) {
        blockOperation_ = BlockOperation::WritePending;
        blockStatus_ = soc1::kBlockBusy;
        return;
    }
    if (blockTransferActive()) {
        failBlockOperation();
        return;
    }
    if (command != soc1::kBlockRead && command != soc1::kBlockWrite) {
        failBlockOperation();
        return;
    }
    if (!blockSlotPresent_) {
        failBlockOperation();
        return;
    }

    const std::size_t offset =
        static_cast<std::size_t>(blockLba_) * soc1::kSectorBytes;
    if (offset > blockImage_.size() ||
        soc1::kSectorBytes > blockImage_.size() - offset) {
        failBlockOperation();
        return;
    }

    blockWordIndex_ = 0;
    if (command == soc1::kBlockWrite) {
        failBlockOperation();
        return;
    }
    blockOperation_ = BlockOperation::ReadPending;
    blockStatus_ = soc1::kBlockBusy;
}

void SocDevices::failBlockOperation() noexcept {
    blockOperation_ = BlockOperation::None;
    blockWordIndex_ = 0;
    blockStatus_ = soc1::kBlockError;
}

bool SocDevices::blockTransferActive() const noexcept {
    return blockOperation_ != BlockOperation::None;
}

} // namespace bitling
