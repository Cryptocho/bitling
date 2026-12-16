#include "sim/cpu.hpp"

#include <array>
#include <cassert>
#include <cfenv>
#include <cstdint>
#include <stdexcept>
#include <vector>

namespace {

using bitling::Chip;
using bitling::Cpu;
using bitling::DebugBreakpoint;
using bitling::Mmio;

class TestMmio final : public Mmio {
public:
    bool read(std::uint32_t address, std::uint32_t& value) override {
        lastRead = address;
        value = readValue;
        cycleAtRead = cpu == nullptr ? 0 : cpu->cycles();
        return readOk;
    }

    bool write(std::uint32_t address, std::uint32_t value) override {
        lastWrite = address;
        writtenValue = value;
        cycleAtWrite = cpu == nullptr ? 0 : cpu->cycles();
        return writeOk;
    }

    std::uint32_t pendingInterrupts() const override { return pending; }
    std::uint64_t time() const override { return clockTicks; }

    std::uint32_t readValue = 0x12345678u;
    std::uint32_t lastRead = 0;
    std::uint32_t lastWrite = 0;
    std::uint32_t writtenValue = 0;
    std::uint64_t cycleAtRead = 0;
    std::uint64_t cycleAtWrite = 0;
    Cpu* cpu = nullptr;
    bool readOk = true;
    bool writeOk = true;
    std::uint32_t pending = 0;
    std::uint64_t clockTicks = 0;
};

constexpr std::uint32_t addi(unsigned rd, unsigned rs1, int imm) {
    return ((static_cast<std::uint32_t>(imm) & 0xfffu) << 20)
         | (rs1 << 15) | (rd << 7) | 0x13u;
}

constexpr std::uint32_t lui(unsigned rd, std::uint32_t value) {
    return (value << 12) | (rd << 7) | 0x37u;
}

constexpr std::uint32_t op(unsigned funct7, unsigned rs2, unsigned rs1,
                           unsigned funct3, unsigned rd) {
    return (funct7 << 25) | (rs2 << 20) | (rs1 << 15)
         | (funct3 << 12) | (rd << 7) | 0x33u;
}

constexpr std::uint32_t load(unsigned funct3, unsigned rd, unsigned rs1, int imm) {
    return ((static_cast<std::uint32_t>(imm) & 0xfffu) << 20)
         | (rs1 << 15) | (funct3 << 12) | (rd << 7) | 0x03u;
}

constexpr std::uint32_t store(unsigned funct3, unsigned rs2, unsigned rs1, int imm) {
    const auto value = static_cast<std::uint32_t>(imm) & 0xfffu;
    return ((value >> 5) << 25) | (rs2 << 20) | (rs1 << 15)
         | (funct3 << 12) | ((value & 31u) << 7) | 0x23u;
}

constexpr std::uint32_t branch(unsigned funct3, unsigned rs1, unsigned rs2, int imm) {
    const auto value = static_cast<std::uint32_t>(imm) & 0x1fffu;
    return (((value >> 12) & 1u) << 31) | (((value >> 5) & 0x3fu) << 25)
         | (rs2 << 20) | (rs1 << 15) | (funct3 << 12)
         | (((value >> 1) & 0xfu) << 8) | (((value >> 11) & 1u) << 7) | 0x63u;
}

constexpr std::uint32_t jal(unsigned rd, int imm) {
    const auto value = static_cast<std::uint32_t>(imm) & 0x1fffffu;
    return (((value >> 20) & 1u) << 31) | (((value >> 1) & 0x3ffu) << 21)
         | (((value >> 11) & 1u) << 20) | (((value >> 12) & 0xffu) << 12)
         | (rd << 7) | 0x6fu;
}

constexpr std::uint32_t jalr(unsigned rd, unsigned rs1, int imm) {
    return ((static_cast<std::uint32_t>(imm) & 0xfffu) << 20)
         | (rs1 << 15) | (rd << 7) | 0x67u;
}

constexpr std::uint32_t slli(unsigned rd, unsigned rs1, unsigned shamt) {
    return (shamt << 20) | (rs1 << 15) | (1u << 12) | (rd << 7) | 0x13u;
}

constexpr std::uint32_t amo(unsigned funct5, unsigned rd, unsigned rs1, unsigned rs2) {
    return (funct5 << 27) | (rs2 << 20) | (rs1 << 15)
         | (2u << 12) | (rd << 7) | 0x2fu;
}

constexpr std::uint32_t csr(unsigned funct3, unsigned rd, unsigned source,
                            std::uint16_t address) {
    return (static_cast<std::uint32_t>(address) << 20) | (source << 15)
         | (funct3 << 12) | (rd << 7) | 0x73u;
}

constexpr std::uint32_t fpOp(unsigned funct7, unsigned rd, unsigned rm,
                             unsigned rs1, unsigned rs2) {
    return (funct7 << 25) | (rs2 << 20) | (rs1 << 15)
         | (rm << 12) | (rd << 7) | 0x53u;
}

constexpr std::uint32_t fpFused(unsigned opcode, unsigned rd, unsigned rm,
                                unsigned rs1, unsigned rs2, unsigned rs3) {
    return (rs3 << 27) | (rs2 << 20) | (rs1 << 15)
         | (rm << 12) | (rd << 7) | opcode;
}

constexpr std::uint32_t fpStore(unsigned rs2, unsigned rs1, int imm) {
    const auto value = static_cast<std::uint32_t>(imm) & 0xfffu;
    return ((value >> 5) << 25) | (rs2 << 20) | (rs1 << 15)
         | (2u << 12) | ((value & 31u) << 7) | 0x27u;
}

constexpr std::uint32_t fpLoad(unsigned rd, unsigned rs1, int imm) {
    return ((static_cast<std::uint32_t>(imm) & 0xfffu) << 20)
         | (rs1 << 15) | (2u << 12) | (rd << 7) | 0x07u;
}

void append(std::vector<std::uint8_t>& image, std::uint32_t instruction) {
    image.push_back(static_cast<std::uint8_t>(instruction));
    image.push_back(static_cast<std::uint8_t>(instruction >> 8));
    image.push_back(static_cast<std::uint8_t>(instruction >> 16));
    image.push_back(static_cast<std::uint8_t>(instruction >> 24));
}

void put16(std::vector<std::uint8_t>& bytes, std::size_t offset, std::uint16_t value) {
    bytes[offset] = static_cast<std::uint8_t>(value);
    bytes[offset + 1] = static_cast<std::uint8_t>(value >> 8);
}

void put32(std::vector<std::uint8_t>& bytes, std::size_t offset, std::uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) {
        bytes[offset + i] = static_cast<std::uint8_t>(value >> (8u * i));
    }
}

void writePhysicalWord(Cpu& cpu, std::uint32_t address, std::uint32_t value) {
    const std::array<std::uint8_t, 4> bytes{
        static_cast<std::uint8_t>(value),
        static_cast<std::uint8_t>(value >> 8),
        static_cast<std::uint8_t>(value >> 16),
        static_cast<std::uint8_t>(value >> 24)
    };
    assert(cpu.writeDebugMemory(address, bytes));
}

std::vector<std::uint8_t> highVirtualElf(std::uint32_t loadAddress,
                                         std::uint32_t memorySize = 8u) {
    std::vector<std::uint8_t> elf(0x114u, 0);
    elf[0] = 0x7f; elf[1] = 'E'; elf[2] = 'L'; elf[3] = 'F';
    elf[4] = 1; elf[5] = 1; elf[6] = 1;
    put16(elf, 16, 2);
    put16(elf, 18, 243);
    put32(elf, 20, 1);
    put32(elf, 24, 0);
    put32(elf, 28, 52);
    put16(elf, 40, 52);
    put16(elf, 42, 32);
    put16(elf, 44, 2);
    put32(elf, 52, 1);      // PT_LOAD startup
    put32(elf, 56, 0x100);
    put32(elf, 60, 0);
    put32(elf, 64, 0);
    put32(elf, 68, 12);
    put32(elf, 72, 12);
    put32(elf, 76, 5);      // R|X
    put32(elf, 80, 0x100);
    put32(elf, 84, 1);      // PT_LOAD high virtual kernel segment
    put32(elf, 88, 0x110);
    put32(elf, 92, 0xc0000000u);
    put32(elf, 96, loadAddress);
    put32(elf, 100, 4);
    put32(elf, 104, memorySize);
    put32(elf, 108, 6);     // R|W
    put32(elf, 112, 1);
    put32(elf, 0x100, lui(1, loadAddress >> 12));
    put32(elf, 0x104, load(2, 2, 1, 0));
    put32(elf, 0x108, 0x0000006fu); // JAL x0,0
    put32(elf, 0x110, 0x76543210u);
    return elf;
}

void testIntegerAndMemory() {
    std::vector<std::uint8_t> image;
    append(image, addi(1, 0, 5));
    append(image, addi(2, 0, -3));
    append(image, op(0, 2, 1, 0, 3));       // add x3,x1,x2
    append(image, op(0, 1, 2, 2, 4));       // slt x4,x2,x1
    append(image, lui(10, 0x20000));
    append(image, store(2, 3, 10, 0));
    append(image, load(2, 5, 10, 0));
    append(image, addi(6, 0, 0));
    append(image, branch(0, 3, 5, 8));      // skip next instruction
    append(image, addi(6, 0, 99));
    append(image, addi(6, 0, 42));

    Cpu cpu(Chip::M0);
    cpu.flash(image);
    TestMmio io;
    io.cpu = &cpu;
    cpu.run(11, io);
    assert(cpu.cycles() == 11);
    assert(cpu.reg(0) == 0);
    assert(cpu.reg(3) == 2);
    assert(cpu.reg(4) == 1);
    assert(cpu.reg(5) == 2);
    assert(cpu.reg(6) == 42);

    cpu.reset();
    assert(cpu.cycles() == 0);
    assert(cpu.pc() == 0);
    assert(cpu.reg(2) == 0x20008000u);
}

void testByteHalfwordMemory() {
    std::vector<std::uint8_t> image;
    append(image, lui(1, 0x20000));
    append(image, addi(2, 0, -1));
    append(image, store(0, 2, 1, 0)); // SB
    append(image, load(0, 3, 1, 0));  // LB
    append(image, load(4, 4, 1, 0));  // LBU
    append(image, addi(2, 0, 0x123));
    append(image, store(1, 2, 1, 2)); // SH
    append(image, load(1, 5, 1, 2));  // LH
    append(image, load(5, 6, 1, 2));  // LHU
    append(image, lui(2, 0x8));       // 0x8000
    append(image, store(1, 2, 1, 4));
    append(image, load(1, 7, 1, 4));
    append(image, load(5, 8, 1, 4));

    Cpu cpu(Chip::M0);
    cpu.flash(image);
    TestMmio io;
    cpu.run(13, io);
    assert(cpu.reg(3) == 0xffffffffu);
    assert(cpu.reg(4) == 0xffu);
    assert(cpu.reg(5) == 0x123u);
    assert(cpu.reg(6) == 0x123u);
    assert(cpu.reg(7) == 0xffff8000u);
    assert(cpu.reg(8) == 0x8000u);
}

void testFlashFetchBoundary() {
    std::vector<std::uint8_t> image(64u * 1024u, 0);
    put32(image, image.size() - 4u, addi(1, 0, 42));
    Cpu cpu(Chip::M0);
    cpu.flash(image);
    TestMmio io;
    std::vector<std::uint32_t> registers(33);
    assert(cpu.readDebugRegisters(registers));
    registers[32] = 64u * 1024u - 4u;
    assert(cpu.writeDebugRegisters(registers));
    cpu.run(1, io);
    assert(cpu.reg(1) == 42u && cpu.pc() == 64u * 1024u);
    cpu.run(1, io);
    assert(cpu.fault() == 1u);
    assert(cpu.csr(0x341) == 64u * 1024u);
    assert(cpu.csr(0x343) == 64u * 1024u);
}

void testIllegalZeroIsStillAnInstructionTrap() {
    const std::array<std::uint8_t, 4> zero{};
    TestMmio io;
    for (const Chip chip : {Chip::M0, Chip::DSP1}) {
        Cpu cpu(chip);
        cpu.flash(zero);
        cpu.run(3, io);
        assert(cpu.cycles() == 3u);
        assert(cpu.pc() == 0u && cpu.fault() == 2u);
        assert(cpu.csr(0x342) == 2u && cpu.csr(0x343) == 0u);
        assert(cpu.csr(0xb02) == 0u); // trap attempts do not retire
    }
}

void testMmioAndAccessFaults() {
    std::vector<std::uint8_t> image;
    append(image, lui(1, 0x40000));
    append(image, addi(2, 0, 0x55));
    append(image, store(2, 2, 1, 4));
    append(image, load(2, 3, 1, 0));
    Cpu cpu(Chip::M0);
    cpu.flash(image);
    TestMmio io;
    io.cpu = &cpu;
    cpu.run(4, io);
    assert(io.lastWrite == 0x40000004u && io.writtenValue == 0x55u);
    assert(io.lastRead == 0x40000000u && cpu.reg(3) == io.readValue);
    assert(io.cycleAtWrite == 3 && io.cycleAtRead == 4);

    image.clear();
    append(image, lui(1, 0x20008));
    append(image, load(2, 3, 1, 0)); // first word beyond M0 SRAM
    cpu.flash(image);
    cpu.run(2, io);
    assert(cpu.fault() == 5u);
    assert(cpu.csr(0x343) == 0x20008000u);

    image.clear();
    append(image, lui(1, 0x20000));
    append(image, load(2, 3, 1, 1)); // misaligned LW
    cpu.flash(image);
    cpu.run(2, io);
    assert(cpu.fault() == 4u);
    assert(cpu.csr(0x343) == 0x20000001u);

    image.clear();
    append(image, lui(1, 0x40000));
    append(image, load(0, 3, 1, 0)); // MMIO byte access is unsupported
    cpu.flash(image);
    cpu.run(2, io);
    assert(cpu.fault() == 5u);

    image.clear();
    append(image, lui(1, 0x40000));
    append(image, store(2, 2, 1, 0));
    cpu.flash(image);
    io.writeOk = false;
    cpu.run(2, io);
    assert(cpu.fault() == 7u);

    image.clear();
    append(image, store(2, 0, 0, 0)); // store to read-only flash
    cpu.flash(image);
    cpu.run(1, io);
    assert(cpu.fault() == 7u && cpu.csr(0x343) == 0u);

    image.clear();
    append(image, addi(1, 0, 2));
    append(image, jalr(5, 1, 0)); // JALR to halfword-aligned PC
    cpu.flash(image);
    cpu.run(2, io);
    assert(cpu.fault() == 0u);
    assert(cpu.csr(0x341) == 4u && cpu.csr(0x343) == 2u);
    assert(cpu.reg(5) == 0u); // link register must not commit on trap

    image.clear();
    append(image, addi(2, 0, 8));
    append(image, jal(1, 6)); // target PC 10 is not instruction-aligned
    cpu.flash(image);
    cpu.run(2, io);
    assert(cpu.fault() == 0u);
    assert(cpu.csr(0x341) == 4u && cpu.csr(0x343) == 10u);
    assert(cpu.reg(1) == 0u);

    image.clear();
    append(image, addi(1, 0, 1));
    append(image, branch(0, 1, 1, 6)); // taken branch to PC 10
    cpu.flash(image);
    cpu.run(2, io);
    assert(cpu.fault() == 0u);
    assert(cpu.csr(0x341) == 4u && cpu.csr(0x343) == 10u);

    image.clear();
    append(image, addi(1, 0, 1));
    append(image, addi(2, 0, 2));
    append(image, branch(0, 1, 2, 6)); // not-taken branch does not trap
    cpu.flash(image);
    cpu.run(3, io);
    assert(!cpu.fault());
    assert(cpu.pc() == 12u);

    image.clear();
    append(image, lui(1, 0x50000));
    append(image, 0x00008067u); // JALR outside the physical map
    cpu.flash(image);
    cpu.run(3, io);
    assert(cpu.fault() == 1u);
    assert(cpu.csr(0x343) == 0x50000000u);
}

void testMultiplyDivideAndChipGating() {
    std::vector<std::uint8_t> image;
    append(image, addi(1, 0, 15));
    append(image, addi(2, 0, 4));
    append(image, op(1, 2, 1, 0, 3)); // mul
    append(image, op(1, 2, 1, 4, 4)); // div
    append(image, op(1, 2, 1, 6, 5)); // rem
    append(image, op(1, 0, 1, 4, 6)); // divide by zero
    append(image, lui(7, 0x80000));
    append(image, addi(8, 0, -1));
    append(image, op(1, 8, 7, 4, 9)); // signed overflow
    append(image, op(1, 8, 7, 6, 10)); // overflow remainder
    append(image, lui(11, 0x80000));
    append(image, addi(12, 0, 2));
    append(image, op(1, 12, 11, 1, 13)); // MULH
    append(image, op(1, 12, 11, 3, 14)); // MULHU
    append(image, op(1, 12, 11, 2, 15)); // MULHSU
    append(image, addi(16, 0, -15));
    append(image, op(1, 2, 16, 4, 17)); // signed DIV
    append(image, op(1, 2, 16, 6, 18)); // signed REM
    append(image, op(1, 2, 16, 5, 19)); // unsigned DIV
    append(image, op(1, 2, 16, 7, 20)); // unsigned REM
    Cpu cpu(Chip::DSP1);
    cpu.flash(image);
    TestMmio io;
    cpu.run(20, io);
    assert(cpu.reg(3) == 60);
    assert(cpu.reg(4) == 3);
    assert(cpu.reg(5) == 3);
    assert(cpu.reg(6) == 0xffffffffu);
    assert(cpu.reg(9) == 0x80000000u);
    assert(cpu.reg(10) == 0);
    assert(cpu.reg(13) == 0xffffffffu);
    assert(cpu.reg(14) == 1u);
    assert(cpu.reg(15) == 0xffffffffu);
    assert(cpu.reg(17) == 0xfffffffdu);
    assert(cpu.reg(18) == 0xfffffffdu);
    assert(cpu.reg(19) == 0x3ffffffcu);
    assert(cpu.reg(20) == 1u);

    image.clear();
    append(image, op(1, 2, 1, 0, 3));
    Cpu m0(Chip::M0);
    m0.flash(image);
    m0.run(1, io);
    assert(m0.fault() == 2u);
    assert(m0.csr(0x342) == 2u);
    assert(m0.csr(0x343) == image[0] + (static_cast<std::uint32_t>(image[1]) << 8)
                                      + (static_cast<std::uint32_t>(image[2]) << 16)
                                      + (static_cast<std::uint32_t>(image[3]) << 24));
}

void testMachineCsrs() {
    std::vector<std::uint8_t> image;
    append(image, addi(1, 0, 0x188));
    append(image, csr(1, 0, 1, 0x300)); // only defined mstatus bits survive
    append(image, csr(2, 2, 0, 0x300));
    append(image, csr(2, 3, 0, 0xb00)); // mcycle
    append(image, csr(2, 4, 0, 0xb02)); // minstret
    Cpu cpu(Chip::M0);
    cpu.flash(image);
    TestMmio io;
    cpu.run(5, io);
    assert(cpu.reg(2) == 0x88u);
    assert(cpu.reg(3) == 4u);
    assert(cpu.reg(4) == 4u);
    assert(cpu.csr(0x301) == 0x40000100u); // RV32I
}

void testSocConfigAndAtomics() {
    Cpu soc(Chip::SOC1);
    assert(soc.reg(2) == 0x20800000u);
    assert(soc.csr(0x301) == 0x40001101u); // RV32IMA
    assert(soc.debugRegisterCount() == 33u);
    Cpu soc4MiB(Chip::SOC1, 4u * 1024u * 1024u);
    assert(soc4MiB.reg(2) == 0x20400000u);
    Cpu soc16MiB(Chip::SOC1, 16u * 1024u * 1024u);
    assert(soc16MiB.reg(2) == 0x21000000u);
    bool rejected = false;
    try {
        Cpu invalid(Chip::SOC1, 3u * 1024u * 1024u);
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    assert(rejected);

    std::vector<std::uint8_t> image;
    append(image, lui(1, 0x20000));
    append(image, addi(1, 1, 0x100));
    append(image, addi(2, 0, 5));
    append(image, amo(0x02, 3, 1, 0)); // LR.W -> 0
    append(image, addi(4, 0, 7));
    append(image, amo(0x03, 5, 1, 4)); // SC.W succeeds
    append(image, amo(0x02, 6, 1, 0)); // LR.W -> 7
    append(image, addi(8, 0, 9));
    append(image, store(2, 8, 1, 4)); // any intervening store may break reservation
    append(image, amo(0x03, 7, 1, 4)); // SC.W fails
    append(image, amo(0x00, 9, 1, 2)); // AMOADD.W: old 7, new 12
    append(image, amo(0x01, 10, 1, 4)); // AMOSWAP.W: old 12, new 7
    append(image, amo(0x10, 11, 1, 2)); // AMOMIN.W: old 7, new 5
    append(image, amo(0x1c, 12, 1, 8)); // AMOMAXU.W: old 5, new 9
    append(image, amo(0x04, 14, 1, 2)); // AMOXOR.W: old 9, new 12
    append(image, amo(0x08, 15, 1, 4)); // AMOOR.W: old 12, new 15
    append(image, amo(0x0c, 16, 1, 8)); // AMOAND.W: old 15, new 9
    append(image, addi(17, 0, -1));
    append(image, amo(0x10, 18, 1, 17)); // signed minimum
    append(image, amo(0x14, 19, 1, 2)); // signed maximum
    append(image, amo(0x18, 20, 1, 17)); // unsigned minimum
    append(image, amo(0x1c, 21, 1, 4)); // unsigned maximum
    append(image, load(2, 13, 1, 0));
    soc.flash(image);
    TestMmio io;
    soc.run(24, io);
    assert(soc.reg(3) == 0u && soc.reg(5) == 0u);
    assert(soc.reg(6) == 7u && soc.reg(7) == 1u);
    assert(soc.reg(9) == 7u && soc.reg(10) == 12u);
    assert(soc.reg(11) == 7u && soc.reg(12) == 5u);
    assert(soc.reg(13) == 7u);
    assert(soc.reg(14) == 9u && soc.reg(15) == 12u && soc.reg(16) == 15u);
    assert(soc.reg(18) == 9u && soc.reg(19) == 0xffffffffu);
    assert(soc.reg(20) == 5u && soc.reg(21) == 5u);

    image.clear();
    append(image, amo(0x00, 3, 1, 2));
    Cpu m0(Chip::M0);
    m0.flash(image);
    m0.run(1, io);
    assert(m0.fault() == 2u);
}

void testSocSv32TranslationAndFaults() {
    std::vector<std::uint8_t> image(0x200u, 0);
    const auto putInstruction = [&](std::size_t address, std::uint32_t inst) {
        put32(image, address, inst);
    };
    putInstruction(0x00, addi(1, 0, 0x80));
    putInstruction(0x04, csr(1, 0, 1, 0x305)); // mtvec
    putInstruction(0x08, lui(1, 0x80020)); // satp: Sv32, root PPN 0x20000
    putInstruction(0x0c, csr(1, 0, 1, 0x180));
    putInstruction(0x10, addi(1, 0, 1));
    putInstruction(0x14, slli(1, 1, 11)); // MPP = S
    putInstruction(0x18, csr(1, 0, 1, 0x300));
    putInstruction(0x1c, addi(1, 0, 0x100));
    putInstruction(0x20, csr(1, 0, 1, 0x341)); // mepc
    putInstruction(0x24, 0x30200073u); // MRET to S-mode code

    putInstruction(0x80, csr(2, 12, 0, 0x342)); // mcause
    putInstruction(0x84, csr(2, 13, 0, 0x343)); // mtval
    putInstruction(0x88, csr(2, 14, 0, 0x341)); // mepc
    putInstruction(0x8c, addi(14, 14, 4));
    putInstruction(0x90, csr(1, 0, 14, 0x341));
    putInstruction(0x94, 0x30200073u);

    putInstruction(0x100, lui(8, 0x40002)); // VA 0x40002000 -> PA 0x20003000
    putInstruction(0x104, load(2, 9, 8, 0));
    putInstruction(0x108, lui(10, 0x50000)); // unmapped root-level VPN
    putInstruction(0x10c, load(2, 11, 10, 0));

    Cpu cpu(Chip::SOC1);
    cpu.flash(image);
    writePhysicalWord(cpu, 0x20000000u, 0x08000401u); // root[0] -> 0x20001000
    writePhysicalWord(cpu, 0x20000400u, 0x08000801u); // root[256] -> 0x20002000
    writePhysicalWord(cpu, 0x20001000u, 0x0000004bu); // S RX identity map for flash
    writePhysicalWord(cpu, 0x20002008u, 0x08000cc7u); // S RWAD map VA 0x40002000
    writePhysicalWord(cpu, 0x20003000u, 0xdecafbadU);
    TestMmio io;
    cpu.run(20, io);
    assert(cpu.reg(9) == 0xdecafbadU);
    assert(cpu.reg(12) == 13u);
    assert(cpu.reg(13) == 0x50000000u);
    assert(cpu.reg(14) == 0x110u);
    assert(cpu.pc() == 0x110u);
    assert(cpu.csr(0x342) == 13u && cpu.csr(0x343) == 0x50000000u);

    std::vector<std::uint8_t> userImage = image;
    put32(userImage, 0x10, addi(1, 0, 0)); // MPP=U rather than S
    Cpu user(Chip::SOC1);
    user.flash(userImage);
    writePhysicalWord(user, 0x20000000u, 0x08000401u);
    writePhysicalWord(user, 0x20000400u, 0x08000801u);
    writePhysicalWord(user, 0x20001000u, 0x0000004bu); // U bit clear on code page
    writePhysicalWord(user, 0x20002008u, 0x08000cc7u);
    writePhysicalWord(user, 0x20003000u, 0xdecafbadU);
    user.run(17, io);
    assert(user.reg(12) == 12u);
    assert(user.reg(13) == 0x100u);
    assert(user.reg(14) == 0x104u);

    std::vector<std::uint8_t> dirtyImage = image;
    put32(dirtyImage, 0x108, store(2, 9, 8, 0));
    Cpu dirty(Chip::SOC1);
    dirty.flash(dirtyImage);
    writePhysicalWord(dirty, 0x20000000u, 0x08000401u);
    writePhysicalWord(dirty, 0x20000400u, 0x08000801u);
    writePhysicalWord(dirty, 0x20001000u, 0x0000004bu);
    writePhysicalWord(dirty, 0x20002008u, 0x08000c47u); // W but D=0
    writePhysicalWord(dirty, 0x20003000u, 0xdecafbadU);
    dirty.run(13, io);
    std::array<std::uint8_t, 4> pteBytes{};
    assert(dirty.readDebugMemory(0x20002008u, pteBytes));
    assert((pteBytes[0] & 0x80u) != 0u); // hardware set PTE.D on the store

    Cpu access(Chip::SOC1);
    access.flash(image);
    writePhysicalWord(access, 0x20000000u, 0x08000401u);
    writePhysicalWord(access, 0x20000400u, 0x08000801u);
    writePhysicalWord(access, 0x20001000u, 0x0000004bu);
    writePhysicalWord(access, 0x20002008u, 0x08000c87u); // A=0 causes a load page fault
    writePhysicalWord(access, 0x20003000u, 0xdecafbadU);
    access.run(12, io);
    assert(access.reg(9) == 0xdecafbadU);
    assert(access.readDebugMemory(0x20002008u, pteBytes));
    assert((pteBytes[0] & 0x40u) != 0u); // hardware set PTE.A on the load

    Cpu permission(Chip::SOC1);
    permission.flash(dirtyImage);
    writePhysicalWord(permission, 0x20000000u, 0x08000401u);
    writePhysicalWord(permission, 0x20000400u, 0x08000801u);
    writePhysicalWord(permission, 0x20001000u, 0x0000004bu);
    writePhysicalWord(permission, 0x20002008u, 0x08000cc3u); // no write permission
    writePhysicalWord(permission, 0x20003000u, 0xdecafbadU);
    permission.run(13, io);
    assert(permission.csr(0x342) == 15u);
    assert(permission.csr(0x343) == 0x40002000u);

    Cpu superpage(Chip::SOC1);
    superpage.flash(image);
    writePhysicalWord(superpage, 0x20000000u, 0x08000401u);
    writePhysicalWord(superpage, 0x20000400u, 0x080004c7u); // level-1 PPN0 is not aligned
    writePhysicalWord(superpage, 0x20001000u, 0x0000004bu);
    superpage.run(12, io);
    assert(superpage.csr(0x342) == 13u);
    assert(superpage.csr(0x343) == 0x40002000u);
}

void testSocInterruptsWfiAndTime() {
    std::vector<std::uint8_t> image;
    append(image, csr(2, 3, 0, 0xc01)); // time low
    append(image, csr(2, 5, 0, 0xc81)); // time high
    append(image, addi(1, 0, 0x80));
    append(image, csr(1, 0, 1, 0x304)); // enable MTIP locally
    append(image, 0x10500073u); // WFI
    append(image, addi(4, 0, 99));
    Cpu waiting(Chip::SOC1);
    waiting.flash(image);
    TestMmio io;
    io.clockTicks = 0x112233445566ull;
    waiting.run(5, io);
    assert(waiting.cycles() == 5u && waiting.pc() == 20u);
    assert(waiting.reg(3) == 0x33445566u);
    assert(waiting.reg(5) == 0x1122u);
    waiting.run(10, io); // idle WFI consumes no extra CPU cycles
    assert(waiting.cycles() == 5u && waiting.pc() == 20u);
    io.pending = 1u << 7; // MTIP wakes WFI; MIE is globally disabled
    waiting.run(1, io);
    assert(waiting.cycles() == 6u && waiting.reg(4) == 99u);

    const auto runMachineInterrupt = [](std::uint32_t pending, std::uint32_t cause) {
        std::vector<std::uint8_t> program;
        append(program, addi(1, 0, 0x80));
        append(program, csr(1, 0, 1, 0x305)); // mtvec
        const std::uint32_t enabledInterrupt = 1u << cause;
        if (enabledInterrupt <= 2047u) {
            append(program, addi(1, 0, static_cast<int>(enabledInterrupt)));
        } else {
            append(program, lui(1, 1));
            append(program, addi(1, 1, -2048));
        }
        append(program, csr(1, 0, 1, 0x304)); // MTIE
        append(program, addi(1, 0, 8));
        append(program, csr(1, 0, 1, 0x300)); // MIE
        const std::uint32_t interruptedPc = static_cast<std::uint32_t>(program.size());
        // Handler inspects the interrupt and its interrupted PC.
        while (program.size() < 0x80u) append(program, 0x00000013u);
        append(program, csr(2, 4, 0, 0x342));
        append(program, csr(2, 5, 0, 0x341));
        append(program, addi(6, 0, 42));
        Cpu cpu(Chip::SOC1);
        cpu.flash(program);
        TestMmio mmio;
        mmio.pending = pending;
        cpu.run(static_cast<std::uint32_t>(interruptedPc / 4u) + 3u, mmio);
        assert(cpu.reg(4) == (0x80000000u | cause));
        assert(cpu.reg(5) == interruptedPc);
        assert(cpu.reg(6) == 42u);
    };
    runMachineInterrupt(1u << 7, 7u);  // CLINT MTIP
    runMachineInterrupt(1u << 11, 11u); // PLIC MEIP

    std::vector<std::uint8_t> supervisor;
    append(supervisor, addi(1, 0, 0x80));
    append(supervisor, csr(1, 0, 1, 0x305)); // mtvec
    append(supervisor, addi(1, 0, 0xa0));
    append(supervisor, csr(1, 0, 1, 0x105)); // stvec
    append(supervisor, addi(1, 0, 1u << 5));
    append(supervisor, csr(1, 0, 1, 0x303)); // delegate STIP
    append(supervisor, csr(1, 0, 1, 0x304)); // enable STIE
    append(supervisor, addi(1, 0, 1));
    append(supervisor, slli(1, 1, 11));
    append(supervisor, addi(1, 1, 2)); // MPP=S, SIE=1
    append(supervisor, csr(1, 0, 1, 0x300));
    append(supervisor, addi(1, 0, 0x40));
    append(supervisor, csr(1, 0, 1, 0x341));
    append(supervisor, addi(1, 0, 1u << 5));
    append(supervisor, csr(1, 0, 1, 0x344)); // M-mode sets software STIP
    append(supervisor, 0x30200073u); // MRET to S
    while (supervisor.size() < 0xa0u) append(supervisor, 0x00000013u);
    append(supervisor, csr(2, 4, 0, 0x142)); // S-mode handler: scause
    append(supervisor, csr(2, 5, 0, 0x141)); // sepc
    Cpu sCpu(Chip::SOC1);
    sCpu.flash(supervisor);
    TestMmio sIo;
    sCpu.run(18, sIo);
    assert(sCpu.reg(4) == (0x80000000u | 5u));
    assert(sCpu.reg(5) == 0x40u);
    assert(sCpu.csr(0x144) == (1u << 5)); // delegated STIP visible through SIP
}

void testSocSupervisorEcallAndReturns() {
    std::vector<std::uint8_t> image(0x100u, 0);
    put32(image, 0x00, addi(1, 0, 0x80));
    put32(image, 0x04, csr(1, 0, 1, 0x305)); // mtvec
    put32(image, 0x08, addi(1, 0, 1));
    put32(image, 0x0c, slli(1, 1, 11)); // MPP=S
    put32(image, 0x10, csr(1, 0, 1, 0x300));
    put32(image, 0x14, addi(1, 0, 0x40));
    put32(image, 0x18, csr(1, 0, 1, 0x341));
    put32(image, 0x1c, 0x30200073u); // MRET to S
    put32(image, 0x40, 0x12000073u); // SFENCE.VMA is a no-op without a TLB
    put32(image, 0x44, addi(1, 0, 0x60));
    put32(image, 0x48, csr(1, 0, 1, 0x141)); // S-mode sepc for SRET
    put32(image, 0x4c, 0x00000073u); // S ECALL (delegation disabled -> M)
    put32(image, 0x50, 0x10200073u); // SRET to U
    put32(image, 0x60, addi(5, 0, 99));
    put32(image, 0x80, csr(2, 3, 0, 0x342)); // M handler observes cause
    put32(image, 0x84, csr(2, 4, 0, 0x341)); // and faulting PC
    put32(image, 0x88, addi(4, 4, 4));
    put32(image, 0x8c, csr(1, 0, 4, 0x341));
    put32(image, 0x90, 0x30200073u);

    Cpu cpu(Chip::SOC1);
    cpu.flash(image);
    TestMmio io;
    cpu.run(19, io);
    assert(cpu.reg(3) == 9u);
    assert(cpu.reg(4) == 0x50u);
    assert(cpu.reg(5) == 99u);
    assert(cpu.csr(0x342) == 9u && cpu.csr(0x341) == 0x50u);
}

void testSocDelegatedSupervisorEcall() {
    std::vector<std::uint8_t> image(0x100u, 0);
    put32(image, 0x00, addi(1, 0, 0x80));
    put32(image, 0x04, csr(1, 0, 1, 0x305));
    put32(image, 0x08, addi(1, 0, 0xa0));
    put32(image, 0x0c, csr(1, 0, 1, 0x105)); // stvec
    put32(image, 0x10, addi(1, 0, 1 << 9));
    put32(image, 0x14, csr(1, 0, 1, 0x302)); // delegate S ECALL
    put32(image, 0x18, addi(1, 0, 1));
    put32(image, 0x1c, slli(1, 1, 11));
    put32(image, 0x20, csr(1, 0, 1, 0x300)); // MPP=S
    put32(image, 0x24, addi(1, 0, 0x40));
    put32(image, 0x28, csr(1, 0, 1, 0x341));
    put32(image, 0x2c, 0x30200073u);
    put32(image, 0x40, 0x00000073u); // S ECALL delegated back to S
    put32(image, 0x44, addi(5, 0, 99));
    put32(image, 0xa0, csr(2, 3, 0, 0x142)); // scause
    put32(image, 0xa4, csr(2, 4, 0, 0x141)); // sepc
    put32(image, 0xa8, addi(4, 4, 4));
    put32(image, 0xac, csr(1, 0, 4, 0x141));
    put32(image, 0xb0, 0x10200073u); // SRET to S after ECALL
    Cpu cpu(Chip::SOC1);
    cpu.flash(image);
    TestMmio io;
    cpu.run(19, io);
    assert(cpu.reg(3) == 9u && cpu.reg(4) == 0x44u);
    assert(cpu.reg(5) == 99u);
    assert(cpu.csr(0x342) == 0u && cpu.csr(0x142) == 9u);
}

void testFloatingPoint() {
    std::vector<std::uint8_t> image;
    append(image, lui(1, 0x3f800));         // x1 = 1.0f
    append(image, fpOp(0x78, 1, 0, 1, 0)); // f1 = x1
    append(image, lui(2, 0x40000));         // x2 = 2.0f
    append(image, fpOp(0x78, 2, 0, 2, 0)); // f2 = x2
    append(image, fpOp(0x00, 3, 0, 1, 2)); // f3 = 3.0f
    append(image, fpOp(0x08, 4, 0, 1, 2)); // f4 = 2.0f
    append(image, fpOp(0x70, 3, 0, 3, 0)); // x3 = f3
    append(image, lui(5, 0x40200));         // x5 = 2.5f
    append(image, fpOp(0x78, 5, 0, 5, 0));
    append(image, fpOp(0x60, 4, 0, 5, 0)); // RNE: 2.5 -> 2
    append(image, fpOp(0x60, 6, 4, 5, 0)); // RMM: 2.5 -> 3
    append(image, lui(7, 0x01000));
    append(image, addi(7, 7, 1));           // 16,777,217
    append(image, fpOp(0x68, 6, 0, 7, 0)); // rounded float + NX
    append(image, fpOp(0x70, 8, 0, 6, 0));
    append(image, csr(2, 9, 0, 0x001));     // read fflags
    append(image, fpOp(0x2c, 7, 0, 2, 0)); // sqrt(2)
    append(image, fpFused(0x43, 9, 0, 1, 2, 3)); // 1 * 2 + 3
    append(image, fpOp(0x70, 12, 0, 9, 0));
    append(image, lui(10, 0x20000));
    append(image, fpStore(3, 10, 0));
    append(image, fpLoad(8, 10, 0));
    append(image, fpOp(0x70, 11, 0, 8, 0));

    Cpu cpu(Chip::DSP1);
    cpu.flash(image);
    TestMmio io;
    cpu.run(23, io);
    assert(cpu.reg(3) == 0x40400000u);
    assert(cpu.reg(4) == 2u);
    assert(cpu.reg(6) == 3u);
    assert(cpu.reg(8) == 0x4b800000u);
    assert((cpu.reg(9) & 1u) != 0u);
    assert(cpu.reg(11) == 0x40400000u);
    assert(cpu.reg(12) == 0x40a00000u);
    assert(cpu.freg(4) == 0x40000000u);
    assert(cpu.freg(7) == 0x3fb504f3u);
    assert((cpu.csr(0x001) & 1u) != 0u);
}

void testRoundingModesAndFenv() {
    std::vector<std::uint8_t> image;
    append(image, lui(1, 0x3f800));         // 1.0
    append(image, fpOp(0x78, 1, 0, 1, 0));
    append(image, lui(2, 0x33800));         // 2^-24
    append(image, fpOp(0x78, 2, 0, 2, 0));
    append(image, fpOp(0x00, 3, 4, 1, 2)); // RMM tie: 1 + 2^-24 -> next float
    append(image, fpOp(0x70, 4, 0, 3, 0)); // read result bits
    append(image, fpOp(0x00, 5, 2, 1, 2)); // RDN tie rounds down
    append(image, fpOp(0x00, 6, 3, 1, 2)); // RUP tie rounds up
    append(image, fpOp(0x70, 14, 0, 5, 0));
    append(image, fpOp(0x70, 15, 0, 6, 0));

    append(image, lui(5, 0x02000));         // 33,554,432
    append(image, addi(5, 5, 1));
    append(image, fpOp(0x68, 6, 4, 5, 0)); // 33,554,433 -> 33,554,432 (nearest)
    append(image, lui(7, 0x01000));         // 16,777,216
    append(image, addi(7, 7, 3));
    append(image, fpOp(0x68, 7, 4, 7, 0)); // halfway -> 16,777,220 (away)
    append(image, fpOp(0x70, 8, 0, 6, 0));
    append(image, fpOp(0x70, 9, 0, 7, 0));

    append(image, lui(10, 0x7fc00));        // quiet NaN
    append(image, fpOp(0x78, 10, 0, 10, 0));
    append(image, fpOp(0x60, 11, 0, 10, 1)); // FCVT.WU.S NaN saturates to UINT_MAX

    append(image, lui(12, 0xbfc00));        // -1.5
    append(image, fpOp(0x78, 12, 0, 12, 0));
    append(image, fpOp(0x60, 13, 4, 12, 0)); // RMM rounds -1.5 to -2
    append(image, csr(2, 16, 0, 0x001)); // NaN conversion raised NV

    Cpu cpu(Chip::DSP1);
    cpu.flash(image);
    TestMmio io;
    const int oldRounding = std::fegetround();
    std::feraiseexcept(FE_DIVBYZERO);
    std::fesetround(FE_DOWNWARD);
    cpu.run(25, io);
    assert(std::fegetround() == FE_DOWNWARD);
    assert((std::fetestexcept(FE_DIVBYZERO) & FE_DIVBYZERO) != 0);
    std::fesetround(oldRounding);
    std::feclearexcept(FE_ALL_EXCEPT);
    assert(cpu.reg(4) == 0x3f800001u);
    assert(cpu.reg(14) == 0x3f800000u);
    assert(cpu.reg(15) == 0x3f800001u);
    assert(cpu.reg(8) == 0x4c000000u);
    assert(cpu.reg(9) == 0x4b800002u);
    assert(cpu.reg(11) == 0xffffffffu);
    assert(cpu.reg(13) == 0xfffffffeu);
    assert((cpu.reg(16) & 0x10u) != 0u);
}

void testReservedDynamicRoundingMode() {
    std::vector<std::uint8_t> image;
    append(image, addi(1, 0, 5));
    append(image, csr(1, 0, 1, 0x002)); // reserved frm is writable
    const std::uint32_t invalid = fpOp(0x00, 3, 7, 1, 2);
    append(image, invalid); // dyn resolves to reserved mode -> illegal
    Cpu cpu(Chip::DSP1);
    cpu.flash(image);
    TestMmio io;
    cpu.run(3, io);
    assert(cpu.fault() == 2u);
    assert(cpu.csr(0x341) == 8u);
    assert(cpu.csr(0x002) == 5u);
    assert(cpu.csr(0x343) == invalid);
}

void testDebugRegistersAndMemory() {
    Cpu m0(Chip::M0);
    const std::array<std::uint8_t, 4> raw{0x13, 0, 0, 0};
    m0.flash(raw);
    assert(m0.debugRegisterCount() == 33u);
    std::vector<std::uint32_t> regs(33);
    assert(m0.readDebugRegisters(regs));
    assert(regs[0] == 0u && regs[32] == 0u);
    regs[0] = 0xffffffffu;
    regs[1] = 0x12345678u;
    regs[32] = 4u;
    assert(m0.writeDebugRegisters(regs));
    assert(m0.reg(0) == 0u && m0.reg(1) == 0x12345678u && m0.pc() == 4u);
    assert(!m0.readDebugRegisters(std::span<std::uint32_t>(regs.data(), 32)));
    assert(!m0.writeDebugRegisters(std::span<const std::uint32_t>(regs.data(), 32)));

    std::array<std::uint8_t, 4> flashBytes{};
    assert(m0.readDebugMemory(0, flashBytes));
    assert(flashBytes == raw);
    const std::array<std::uint8_t, 3> ramBytes{0x11, 0x22, 0x33};
    assert(m0.writeDebugMemory(0x20000001u, ramBytes));
    std::array<std::uint8_t, 3> copied{};
    assert(m0.readDebugMemory(0x20000001u, copied) && copied == ramBytes);
    assert(!m0.writeDebugMemory(0, ramBytes));
    assert(!m0.readDebugMemory(0x40000000u, copied));
    assert(!m0.writeDebugMemory(0x20007ffeu, ramBytes));
    assert(!m0.readDebugMemory(0x20007ffeu, copied));
    m0.reset();
    copied.fill(0xff);
    assert(m0.readDebugMemory(0x20000001u, copied));
    const std::array<std::uint8_t, 3> zeroed{};
    assert(copied == zeroed);

    Cpu dsp(Chip::DSP1);
    dsp.flash(raw);
    assert(dsp.debugRegisterCount() == 68u);
    std::vector<std::uint32_t> fpRegs(68);
    assert(dsp.readDebugRegisters(fpRegs));
    fpRegs[0] = 0xfeedfaceu;
    fpRegs[1] = 0x87654321u;
    fpRegs[32] = 4u;
    fpRegs[33] = 0x7fc00001u;
    fpRegs[65] = 0x1fu; // P write to fflags; stale fcsr alias must not undo it.
    assert(dsp.writeDebugRegisters(fpRegs));
    assert(dsp.reg(0) == 0 && dsp.reg(1) == 0x87654321u);
    assert(dsp.freg(0) == 0x7fc00001u && dsp.pc() == 4u);
    assert(dsp.readDebugRegisters(fpRegs));
    assert(fpRegs[65] == 0x1fu && fpRegs[66] == 0 && fpRegs[67] == 0x1fu);

    fpRegs[67] = 0x61u; // P write to fcsr updates both aliases.
    assert(dsp.writeDebugRegisters(fpRegs));
    assert(dsp.readDebugRegisters(fpRegs));
    assert(fpRegs[65] == 1u && fpRegs[66] == 3u && fpRegs[67] == 0x61u);

    fpRegs[65] = 2u; // P write to fflags leaves frm unchanged.
    assert(dsp.writeDebugRegisters(fpRegs));
    assert(dsp.readDebugRegisters(fpRegs));
    assert(fpRegs[65] == 2u && fpRegs[66] == 3u && fpRegs[67] == 0x62u);

    const std::uint32_t oldX1 = dsp.reg(1);
    fpRegs[1] = 0xdeadbeefu;
    fpRegs[65] = 3u;
    fpRegs[66] = 2u;
    fpRegs[67] = 0x61u; // conflicting simultaneous alias updates are rejected atomically
    assert(!dsp.writeDebugRegisters(fpRegs));
    assert(dsp.reg(1) == oldX1);
    assert(dsp.csr(0x003) == 0x62u);
}

void testDebugBreakpointsAndSingleStep() {
    std::vector<std::uint8_t> image;
    append(image, addi(1, 0, 1));
    append(image, addi(3, 0, 2));
    append(image, 0x0000006fu); // JAL x0,0
    Cpu cpu(Chip::M0);
    cpu.flash(image);
    TestMmio io;
    const DebugBreakpoint software{DebugBreakpoint::Kind::Software, 4u, 4u};
    const DebugBreakpoint hardwareAtSamePc{DebugBreakpoint::Kind::Hardware, 4u, 4u};
    assert(cpu.addDebugBreakpoint(software));
    assert(cpu.addDebugBreakpoint(software)); // duplicate insertion is idempotent
    assert(cpu.addDebugBreakpoint(hardwareAtSamePc));
    assert(!cpu.addDebugBreakpoint({DebugBreakpoint::Kind::Software, 4u, 0u}));
    assert(!cpu.addDebugBreakpoint({DebugBreakpoint::Kind::Hardware, 2u, 2u}));
    assert(!cpu.addDebugBreakpoint({DebugBreakpoint::Kind::Hardware, 0xfffffffcu, 8u}));

    cpu.run(8, io);
    assert(cpu.cycles() == 1u && cpu.pc() == 4u);
    assert(cpu.reg(1) == 1u && cpu.reg(3) == 0u);
    assert(cpu.debugBreakpointHit() == software);

    cpu.run(1, io); // resume skips the current breakpoint exactly once
    assert(cpu.cycles() == 2u && cpu.pc() == 8u);
    assert(cpu.reg(3) == 2u && !cpu.debugBreakpointHit());

    assert(cpu.removeDebugBreakpoint(software));
    assert(!cpu.removeDebugBreakpoint(software));
    assert(cpu.removeDebugBreakpoint(hardwareAtSamePc));
    const DebugBreakpoint hardware{DebugBreakpoint::Kind::Hardware, 8u, 4u};
    assert(cpu.addDebugBreakpoint(hardware));
    cpu.run(1, io);
    assert(cpu.cycles() == 2u && cpu.pc() == 8u);
    assert(cpu.debugBreakpointHit() == hardware);

    cpu.debugStep(io); // one instruction despite starting at the breakpoint
    assert(cpu.cycles() == 3u && cpu.pc() == 8u);
    assert(cpu.debugBreakpointHit() == hardware);
    cpu.clearDebugBreakpoints();
    assert(!cpu.debugBreakpointHit());
    assert(!cpu.removeDebugBreakpoint(hardware));
}

void testTrapReturnAndMalformedImages() {
    std::vector<std::uint8_t> image;
    append(image, addi(1, 0, 16));
    append(image, csr(1, 0, 1, 0x305)); // mtvec = 16
    append(image, 0x00000073u);          // ecall, handler skips it
    append(image, addi(6, 0, 17));
    append(image, csr(2, 7, 0, 0x341)); // handler: read mepc
    append(image, addi(7, 7, 4));
    append(image, csr(1, 0, 7, 0x341)); // advance mepc
    append(image, 0x30200073u);         // mret
    Cpu cpu(Chip::M0);
    cpu.flash(image);
    TestMmio io;
    cpu.run(8, io);
    assert(cpu.fault() == 11u);
    assert(cpu.csr(0x342) == 11u);
    assert(cpu.csr(0x341) == 12u);
    assert(cpu.reg(6) == 17u);

    std::vector<std::uint8_t> elf(0x124u, 0);
    elf[0] = 0x7f; elf[1] = 'E'; elf[2] = 'L'; elf[3] = 'F';
    elf[4] = 1; elf[5] = 1; elf[6] = 1;
    put16(elf, 16, 2);
    put16(elf, 18, 243);
    put32(elf, 20, 1);
    put32(elf, 24, 0);
    put32(elf, 28, 52);
    put16(elf, 40, 52);
    put16(elf, 42, 32);
    put16(elf, 44, 2);
    put32(elf, 52, 1);      // PT_LOAD text
    put32(elf, 56, 0x100);
    put32(elf, 60, 0);
    put32(elf, 64, 0);
    put32(elf, 68, 32);
    put32(elf, 72, 32);
    put32(elf, 76, 5);      // R|X
    put32(elf, 80, 0x100);
    put32(elf, 84, 1);      // PT_LOAD .data/.bss
    put32(elf, 88, 0x120);
    put32(elf, 92, 0x20000000u);
    put32(elf, 96, 0x00001000u); // data LMA in flash, VMA in SRAM
    put32(elf, 100, 4);
    put32(elf, 104, 8);
    put32(elf, 108, 6);     // R|W
    put32(elf, 112, 1);
    const std::array<std::uint32_t, 8> program{
        lui(1, 0x20000), load(2, 2, 1, 0), load(2, 3, 1, 4),
        lui(4, 1), load(2, 5, 4, 0), addi(6, 0, 0),
        store(2, 6, 1, 0), 0x0000006fu
    };
    for (std::size_t i = 0; i < program.size(); ++i) {
        put32(elf, 0x100 + i * 4, program[i]);
    }
    put32(elf, 0x120, 0x76543210u);
    Cpu socElf(Chip::SOC1);
    socElf.flash(elf);
    socElf.run(7, io);
    assert(socElf.reg(2) == 0x76543210u); // SOC1 mold-style SRAM VMA initialization
    assert(socElf.reg(5) == 0x76543210u); // physical flash LMA is retained

    Cpu elfCpu(Chip::M0);
    elfCpu.flash(elf);
    elfCpu.run(7, io);
    assert(elfCpu.reg(2) == 0x76543210u);
    assert(elfCpu.reg(3) == 0u); // BSS was zero-filled
    assert(elfCpu.reg(5) == 0x76543210u); // physical flash LMA remains initialized
    assert(elfCpu.pc() == 28u);

    elfCpu.reset();
    elfCpu.run(2, io);
    assert(elfCpu.reg(2) == 0x76543210u); // reset restores the SRAM VMA image

    const auto oldPc = elfCpu.pc();
    std::vector<std::uint8_t> malformed = elf;
    put32(malformed, 28, 0xfffffff0u); // truncated program table
    bool rejected = false;
    try {
        elfCpu.flash(malformed);
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    assert(rejected && elfCpu.pc() == oldPc);
    assert(elfCpu.cycles() == 2);

    rejected = false;
    std::vector<std::uint8_t> tooLarge(64u * 1024u + 1u);
    try {
        elfCpu.flash(tooLarge);
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    assert(rejected);
}

void testSocHighVirtualElfLoadBounds() {
    constexpr std::uint32_t dataAddress = 0x20001000u;
    Cpu cpu(Chip::SOC1);
    cpu.flash(highVirtualElf(dataAddress));
    TestMmio io;
    cpu.run(2, io);
    assert(cpu.reg(2) == 0x76543210u);
    std::array<std::uint8_t, 4> bss{};
    assert(cpu.readDebugMemory(dataAddress + 4u, bss));
    const std::array<std::uint8_t, 4> zeros{};
    assert(bss == zeros);
    std::array<std::uint8_t, 1> highVirtualByte{};
    assert(!cpu.readDebugMemory(0xc0000000u, highVirtualByte));

    Cpu flashLma(Chip::SOC1);
    flashLma.flash(highVirtualElf(0x1000u));
    flashLma.run(2, io);
    assert(flashLma.reg(2) == 0x76543210u);
    assert(flashLma.readDebugMemory(0x1004u, bss));
    assert(bss == zeros);

    const std::uint32_t oldPc = cpu.pc();
    const std::uint64_t oldCycles = cpu.cycles();
    const auto rejects = [](Cpu& target, std::uint32_t lma) {
        bool rejected = false;
        try {
            target.flash(highVirtualElf(lma));
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        return rejected;
    };
    assert(rejects(cpu, 0x207ffffcu)); // file fits, p_memsz crosses the RAM end
    assert(cpu.pc() == oldPc && cpu.cycles() == oldCycles);
    assert(rejects(cpu, 0x20800000u)); // begins beyond default SOC1 RAM
    assert(rejects(cpu, 0x001ffffcu)); // file fits, p_memsz crosses Flash end
}

} // namespace

int main() {
    testIntegerAndMemory();
    testByteHalfwordMemory();
    testFlashFetchBoundary();
    testIllegalZeroIsStillAnInstructionTrap();
    testMmioAndAccessFaults();
    testMultiplyDivideAndChipGating();
    testMachineCsrs();
    testSocConfigAndAtomics();
    testSocSv32TranslationAndFaults();
    testSocInterruptsWfiAndTime();
    testSocSupervisorEcallAndReturns();
    testSocDelegatedSupervisorEcall();
    testFloatingPoint();
    testRoundingModesAndFenv();
    testReservedDynamicRoundingMode();
    testDebugRegistersAndMemory();
    testDebugBreakpointsAndSingleStep();
    testTrapReturnAndMalformedImages();
    testSocHighVirtualElfLoadBounds();
}
