#include "sim/soc_devices.hpp"

#include <algorithm>
#include <cstdint>
#include <iostream>
#include <span>
#include <stdexcept>
#include <vector>

namespace {

using bitling::SocDevices;

void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

void write(SocDevices& devices, std::uint32_t address, std::uint32_t value) {
    require(devices.write(address, value), "SOC device rejected a mapped write");
}

std::uint32_t read(SocDevices& devices, std::uint32_t address) {
    std::uint32_t value = 0;
    require(devices.read(address, value), "SOC device rejected a mapped read");
    return value;
}

std::uint32_t readAt(SocDevices& devices, std::uint32_t address,
                     std::uint64_t nowSamples) {
    std::uint32_t value = 0;
    require(devices.readAt(address, value, nowSamples),
            "SOC device rejected a mapped sample-indexed read");
    return value;
}

void testTimerCompareAndRollover() {
    SocDevices devices;
    require(devices.time() == 0, "mtime did not start at zero");
    require(devices.pendingInterrupts() == 0,
            "timer interrupt asserted before mtime reached mtimecmp");
    require(!devices.write(bitling::soc1::kMtimeLow, 100) &&
                !devices.write(bitling::soc1::kMtimeHigh, 1) &&
                devices.time() == 0,
            "sample-clock-driven mtime accepted a write");

    write(devices, bitling::soc1::kMtimecmpHigh, 0);
    write(devices, bitling::soc1::kMtimecmpLow, 2);
    devices.tickSample();
    devices.tickSample();
    require(devices.time() == 2, "sample ticks did not advance mtime");
    require(devices.pendingInterrupts() == bitling::soc1::kMtip,
            "timer interrupt did not assert at mtimecmp");

    write(devices, bitling::soc1::kMtimecmpLow, 3);
    require(devices.pendingInterrupts() == 0,
            "moving mtimecmp ahead did not clear timer interrupt");

    write(devices, bitling::soc1::kMtimecmpHigh, 0xffffffff);
    write(devices, bitling::soc1::kMtimecmpLow, 0xffffffff);
    require(devices.pendingInterruptsAt(UINT64_MAX) == bitling::soc1::kMtip &&
                devices.pendingInterruptsAt(0) == 0,
            "absolute timer compare did not clear across timestamp rollover");
}

void testSampleIndexedTimeAndInterrupts() {
    SocDevices devices;
    write(devices, bitling::soc1::kMtimecmpHigh, 0);
    write(devices, bitling::soc1::kMtimecmpLow, 5);

    constexpr std::uint64_t nowSamples = 0x0000000100000007ULL;
    require(readAt(devices, bitling::soc1::kMtimeLow, nowSamples) == 7 &&
                readAt(devices, bitling::soc1::kMtimeHigh, nowSamples) == 1,
            "sample-indexed mtime read did not use the supplied timestamp");
    require(!devices.write(bitling::soc1::kMtimeLow, 99),
            "sample-indexed mtime accepted a write inconsistent with its clock");
    require(devices.time() == 0 && devices.pendingInterrupts() == 0,
            "sample-indexed read mutated the device clock");

    std::uint32_t value = 0;
    require(devices.readAt(bitling::soc1::kMtimecmpLow, value, nowSamples) &&
                value == 5,
            "readAt did not delegate non-mtime registers");
    require(devices.pendingInterruptsAt(4) == 0 &&
                devices.pendingInterruptsAt(5) == bitling::soc1::kMtip,
            "sample-indexed timer interrupt did not follow mtimecmp");
    require(devices.time() == 0 && devices.pendingInterrupts() == 0,
            "sample-indexed interrupt query mutated device state");

    devices.setExternalInterrupt(true);
    write(devices, bitling::soc1::kPlicEnable,
          bitling::soc1::kExternalSourceBit);
    require(devices.pendingInterruptsAt(4) == bitling::soc1::kMeip &&
                devices.pendingInterruptsAt(5) ==
                    (bitling::soc1::kMtip | bitling::soc1::kMeip),
            "sample-indexed interrupt query lost external pending state");
}

void testExternalInterruptClaimAndComplete() {
    SocDevices devices;
    devices.setExternalInterrupt(true);
    require(devices.pendingInterrupts() == 0,
            "disabled PLIC source asserted MEIP");
    require(read(devices, bitling::soc1::kPlicPending) ==
                bitling::soc1::kExternalSourceBit,
            "PLIC did not report the asserted pending source");
    require(read(devices, bitling::soc1::kPlicClaimComplete) == 0,
            "disabled PLIC source was claimable");

    write(devices, bitling::soc1::kPlicEnable,
          bitling::soc1::kExternalSourceBit);
    require(devices.pendingInterrupts() == bitling::soc1::kMeip,
            "enabled external source did not assert MEIP");
    require(read(devices, bitling::soc1::kPlicClaimComplete) ==
                bitling::soc1::kExternalSource,
            "PLIC claim did not return source 1");
    require(read(devices, bitling::soc1::kPlicPending) == 0 &&
                devices.pendingInterrupts() == 0,
            "claimed source remained pending");

    write(devices, bitling::soc1::kPlicClaimComplete,
          bitling::soc1::kExternalSource);
    require(read(devices, bitling::soc1::kPlicPending) ==
                bitling::soc1::kExternalSourceBit &&
                devices.pendingInterrupts() == bitling::soc1::kMeip,
            "completing an asserted level did not repend it");

    require(read(devices, bitling::soc1::kPlicClaimComplete) ==
                bitling::soc1::kExternalSource,
            "re-pended source could not be claimed");
    devices.setExternalInterrupt(false);
    write(devices, bitling::soc1::kPlicClaimComplete,
          bitling::soc1::kExternalSource);
    require(read(devices, bitling::soc1::kPlicPending) == 0 &&
                devices.pendingInterrupts() == 0,
            "deasserted external source remained pending after completion");
}

void testBlockReadWriteErrorsAndPersistence() {
    SocDevices devices;
    std::vector<std::uint8_t> image(bitling::soc1::kBlockImageBytes, 0);
    const std::size_t readOffset = bitling::soc1::kSectorBytes;
    for (std::size_t i = 0; i < bitling::soc1::kSectorBytes; ++i) {
        image[readOffset + i] = static_cast<std::uint8_t>(i ^ 0xa5);
    }
    require(devices.restoreBlockImage(image),
            "valid deterministic image restore failed");
    require(!devices.blockDirty(), "restore incorrectly marked image dirty");
    require(!devices.restoreBlockImage(std::span<const std::uint8_t>(image).first(1)),
            "partial image restore was accepted");

    write(devices, bitling::soc1::kBlockLba, 1);
    write(devices, bitling::soc1::kBlockCommand, bitling::soc1::kBlockRead);
    require(read(devices, bitling::soc1::kBlockStatus) ==
                bitling::soc1::kBlockBusy,
            "read command did not become busy");
    require(read(devices, bitling::soc1::kBlockData) == 0 &&
                read(devices, bitling::soc1::kBlockStatus) ==
                    bitling::soc1::kBlockBusy,
            "READ FIFO was exposed before quantum completion");
    devices.completeQuantum();
    require(read(devices, bitling::soc1::kBlockStatus) ==
                bitling::soc1::kBlockDone,
            "read did not become ready at quantum completion");
    for (std::size_t word = 0; word < bitling::soc1::kSectorBytes / 4; ++word) {
        const std::size_t offset = readOffset + word * 4;
        const std::uint32_t expected =
            static_cast<std::uint32_t>(image[offset]) |
            (static_cast<std::uint32_t>(image[offset + 1]) << 8) |
            (static_cast<std::uint32_t>(image[offset + 2]) << 16) |
            (static_cast<std::uint32_t>(image[offset + 3]) << 24);
        require(read(devices, bitling::soc1::kBlockData) == expected,
                "read FIFO returned an incorrect little-endian sector word");
    }
    require(read(devices, bitling::soc1::kBlockStatus) ==
                bitling::soc1::kBlockDone,
            "read FIFO drain did not complete");

    write(devices, bitling::soc1::kBlockCommand, 0);
    require(read(devices, bitling::soc1::kBlockStatus) == 0,
            "CMD=0 did not clear DONE");
    write(devices, bitling::soc1::kBlockLba, 2);
    std::vector<std::uint8_t> expectedImage = image;
    const std::size_t writeOffset = 2 * bitling::soc1::kSectorBytes;
    for (std::size_t word = 0; word < bitling::soc1::kSectorBytes / 4; ++word) {
        const std::uint32_t value =
            0xaabbcc00u | static_cast<std::uint32_t>(word);
        write(devices, bitling::soc1::kBlockData, value);
        for (std::size_t byte = 0; byte < 4; ++byte) {
            expectedImage[writeOffset + word * 4 + byte] =
                static_cast<std::uint8_t>(value >> (byte * 8));
        }
    }
    require(read(devices, bitling::soc1::kBlockStatus) ==
                bitling::soc1::kBlockBusy,
            "write FIFO fill did not stay busy before the command");
    require(devices.blockImage()[writeOffset] == 0,
            "write FIFO modified the image before CMD=WRITE");
    write(devices, bitling::soc1::kBlockCommand, bitling::soc1::kBlockWrite);
    require(read(devices, bitling::soc1::kBlockStatus) ==
                bitling::soc1::kBlockBusy,
            "CMD=WRITE did not wait for quantum completion");
    require(devices.blockImage()[writeOffset] == 0,
            "CMD=WRITE committed before the quantum boundary");
    devices.completeQuantum();
    require(read(devices, bitling::soc1::kBlockStatus) ==
                bitling::soc1::kBlockDone,
            "CMD=WRITE did not complete at the quantum boundary");
    require(devices.blockDirty(), "successful write did not mark image dirty");

    const std::vector<std::uint8_t> persisted(
        devices.blockImage().begin(), devices.blockImage().end());
    SocDevices restored;
    require(restored.restoreBlockImage(persisted),
            "persisted image could not be restored into another device");
    require(std::equal(restored.blockImage().begin(),
                       restored.blockImage().end(), expectedImage.begin()),
            "restored image did not preserve written sector bytes");
    require(!restored.blockDirty(),
            "restored persistent image was marked dirty");

    devices.clearBlockDirty();
    require(!devices.blockDirty(), "dirty state did not clear");
    write(devices, bitling::soc1::kBlockCommand, 0);
    write(devices, bitling::soc1::kBlockLba,
          bitling::soc1::kBlockImageBytes / bitling::soc1::kSectorBytes);
    write(devices, bitling::soc1::kBlockCommand, bitling::soc1::kBlockRead);
    require(read(devices, bitling::soc1::kBlockStatus) ==
                bitling::soc1::kBlockError,
            "out-of-range LBA did not report ERR");
    write(devices, bitling::soc1::kBlockLba, 0);
    write(devices, bitling::soc1::kBlockCommand, bitling::soc1::kBlockRead);
    require(read(devices, bitling::soc1::kBlockStatus) ==
                bitling::soc1::kBlockError,
            "new command cleared ERR without CMD=0");
    write(devices, bitling::soc1::kBlockCommand, 0);
    require(read(devices, bitling::soc1::kBlockStatus) == 0,
            "CMD=0 did not clear ERR");

    write(devices, bitling::soc1::kBlockLba, 3);
    write(devices, bitling::soc1::kBlockData, 0xfeedcafe);
    write(devices, bitling::soc1::kBlockCommand, bitling::soc1::kBlockWrite);
    require(read(devices, bitling::soc1::kBlockStatus) ==
                bitling::soc1::kBlockError,
            "incomplete write did not report ERR");
    require(devices.blockImage()[3 * bitling::soc1::kSectorBytes] == 0,
            "incomplete write modified the image");
    write(devices, bitling::soc1::kBlockCommand, 0);
    require(read(devices, bitling::soc1::kBlockStatus) == 0,
            "CMD=0 did not clear incomplete-write ERR");
    (void)read(devices, bitling::soc1::kBlockData);
    require(read(devices, bitling::soc1::kBlockStatus) ==
                bitling::soc1::kBlockError,
            "out-of-order data read did not report ERR");
    write(devices, bitling::soc1::kBlockCommand, 0);

    SocDevices absent(false);
    require(absent.blockImage().size() == bitling::soc1::kBlockImageBytes,
            "absent slot did not retain its backing image");
    require(absent.restoreBlockImage(image),
            "absent slot rejected workspace image restoration");
    write(absent, bitling::soc1::kBlockLba, 0);
    write(absent, bitling::soc1::kBlockCommand, bitling::soc1::kBlockRead);
    require(read(absent, bitling::soc1::kBlockStatus) ==
                bitling::soc1::kBlockError,
            "missing block slot did not report ERR");
    write(absent, bitling::soc1::kBlockCommand, 0);
    absent.setBlockSlotPresent(true);
    write(absent, bitling::soc1::kBlockLba, 1);
    write(absent, bitling::soc1::kBlockCommand, bitling::soc1::kBlockRead);
    require(read(absent, bitling::soc1::kBlockStatus) ==
                bitling::soc1::kBlockBusy,
            "electrically present slot did not start a read");
    absent.completeQuantum();
    require(read(absent, bitling::soc1::kBlockStatus) ==
                bitling::soc1::kBlockDone,
            "electrically present slot did not complete the read");
    require(read(absent, bitling::soc1::kBlockData) != 0,
            "restored backing image was lost while the slot was absent");

    write(absent, bitling::soc1::kBlockCommand, 0);
    write(absent, bitling::soc1::kBlockLba, 3);
    for (std::size_t word = 0; word < bitling::soc1::kSectorBytes / 4; ++word) {
        write(absent, bitling::soc1::kBlockData, 0xfeed0000u | word);
    }
    write(absent, bitling::soc1::kBlockCommand, bitling::soc1::kBlockWrite);
    require(read(absent, bitling::soc1::kBlockStatus) ==
                bitling::soc1::kBlockBusy,
            "pending write did not wait for a quantum boundary");
    absent.setBlockSlotPresent(false);
    require(read(absent, bitling::soc1::kBlockStatus) ==
                bitling::soc1::kBlockError,
            "disconnecting the slot did not abort pending I/O");
    absent.completeQuantum();
    require(absent.blockImage()[3 * bitling::soc1::kSectorBytes] == 0 &&
                !absent.blockDirty(),
            "disconnected slot committed a pending write");
}

} // namespace

int main() {
    try {
        testTimerCompareAndRollover();
        testSampleIndexedTimeAndInterrupts();
        testExternalInterruptClaimAndComplete();
        testBlockReadWriteErrorsAndPersistence();
    } catch (const std::exception& error) {
        std::cerr << "SOC device test failed: " << error.what() << '\n';
        return 1;
    }

    std::cout << "SOC device tests passed\n";
    return 0;
}
