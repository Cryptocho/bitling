#include "cpu.hpp"

#include <algorithm>
#include <bit>
#include <cfenv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

namespace bitling {
namespace {

constexpr std::uint32_t kFlashBase = 0x00000000u;
constexpr std::uint32_t kRamBase = 0x20000000u;
constexpr std::uint32_t kMmioBase = 0x40000000u;
constexpr std::uint64_t kMmioEnd = 0x40010000ull;
constexpr std::uint16_t kMstatus = 0x300;
constexpr std::uint16_t kMisa = 0x301;
constexpr std::uint16_t kMie = 0x304;
constexpr std::uint16_t kMtvec = 0x305;
constexpr std::uint16_t kMscratch = 0x340;
constexpr std::uint16_t kMepc = 0x341;
constexpr std::uint16_t kMcause = 0x342;
constexpr std::uint16_t kMtval = 0x343;
constexpr std::uint16_t kMip = 0x344;
constexpr std::uint16_t kFflags = 0x001;
constexpr std::uint16_t kFrm = 0x002;
constexpr std::uint16_t kFcsr = 0x003;
constexpr std::uint32_t kFflagMask = 0x1fu;

struct Trap {
    std::uint32_t cause;
    std::uint32_t value;
};

std::uint32_t signExtend(std::uint32_t value, unsigned bits) {
    const std::uint32_t sign = 1u << (bits - 1);
    return (value ^ sign) - sign;
}

std::uint32_t signedLess(std::uint32_t lhs, std::uint32_t rhs) {
    return std::bit_cast<std::int32_t>(lhs) < std::bit_cast<std::int32_t>(rhs);
}

std::uint32_t arithmeticShiftRight(std::uint32_t value, unsigned amount) {
    amount &= 31u;
    if (amount == 0) {
        return value;
    }
    const std::uint32_t shifted = value >> amount;
    if ((value & 0x80000000u) == 0) {
        return shifted;
    }
    return shifted | (~std::uint32_t{0} << (32u - amount));
}

std::uint32_t readLe32(std::span<const std::uint8_t> bytes, std::size_t offset) {
    return static_cast<std::uint32_t>(bytes[offset])
         | (static_cast<std::uint32_t>(bytes[offset + 1]) << 8)
         | (static_cast<std::uint32_t>(bytes[offset + 2]) << 16)
         | (static_cast<std::uint32_t>(bytes[offset + 3]) << 24);
}

std::uint16_t readLe16(std::span<const std::uint8_t> bytes, std::size_t offset) {
    return static_cast<std::uint16_t>(bytes[offset])
         | static_cast<std::uint16_t>(static_cast<std::uint16_t>(bytes[offset + 1]) << 8);
}

std::uint32_t floatBits(float value) {
    return std::bit_cast<std::uint32_t>(value);
}

float bitsFloat(std::uint32_t value) {
    return std::bit_cast<float>(value);
}

bool isNanBits(std::uint32_t value) {
    return (value & 0x7f800000u) == 0x7f800000u && (value & 0x007fffffu) != 0;
}

bool isSignalingNanBits(std::uint32_t value) {
    return isNanBits(value) && (value & 0x00400000u) == 0;
}

std::uint32_t canonicalFloatBits(float value) {
    const std::uint32_t bits = floatBits(value);
    return isNanBits(bits) ? 0x7fc00000u : bits;
}

int hostRoundingMode(std::uint32_t mode) {
    switch (mode) {
    case 0: return FE_TONEAREST; // RNE
    case 1: return FE_TOWARDZERO; // RTZ
    case 2: return FE_DOWNWARD; // RDN
    case 3: return FE_UPWARD; // RUP
    case 4: return FE_TONEAREST; // RMM (host does not expose ties-away)
    default: return -1;
    }
}

std::uint32_t flagsFromHost(int flags) {
    std::uint32_t result = 0;
    if ((flags & FE_INEXACT) != 0) result |= 1u;
    if ((flags & FE_UNDERFLOW) != 0) result |= 2u;
    if ((flags & FE_OVERFLOW) != 0) result |= 4u;
    if ((flags & FE_DIVBYZERO) != 0) result |= 8u;
    if ((flags & FE_INVALID) != 0) result |= 16u;
    return result;
}

float roundFloatRmm(long double exact) {
    if (std::isnan(exact)) return std::numeric_limits<float>::quiet_NaN();
    if (std::isinf(exact)) {
        return std::signbit(exact) ? -std::numeric_limits<float>::infinity()
                                   : std::numeric_limits<float>::infinity();
    }

    const int previous = std::fegetround();
    fexcept_t savedFlags{};
    std::fegetexceptflag(&savedFlags, FE_ALL_EXCEPT);
    std::fesetround(FE_TONEAREST);
    volatile long double source = exact;
    volatile float rounded = static_cast<float>(source);
    const float nearest = rounded;
    std::fesetround(previous);
    std::fesetexceptflag(&savedFlags, FE_ALL_EXCEPT);

    if (std::isinf(nearest)) {
        const long double max = std::numeric_limits<float>::max();
        const long double previousFloat =
            static_cast<long double>(std::nextafter(std::numeric_limits<float>::max(), 0.0f));
        const long double halfway = max + (max - previousFloat) / 2.0L;
        const float magnitude = std::fabs(exact) >= halfway
            ? std::numeric_limits<float>::infinity() : std::numeric_limits<float>::max();
        return std::signbit(exact) ? -magnitude : magnitude;
    }

    const float lower = std::nextafter(nearest, -std::numeric_limits<float>::infinity());
    const float upper = std::nextafter(nearest, std::numeric_limits<float>::infinity());
    float best = nearest;
    long double bestDistance = std::fabs(exact - static_cast<long double>(nearest));
    for (const float candidate : {lower, upper}) {
        const long double distance = std::fabs(exact - static_cast<long double>(candidate));
        if (distance < bestDistance
            || (distance == bestDistance
                && std::fabs(candidate) > std::fabs(best))) {
            best = candidate;
            bestDistance = distance;
        }
    }
    return best;
}

float roundRmmResult(long double exact, std::uint32_t& flags) {
    const float result = roundFloatRmm(exact);
    if (std::isfinite(exact) && static_cast<long double>(result) != exact) {
        flags |= 1u;
        if (std::isinf(result)) {
            flags |= 4u;
        } else if (std::fpclassify(result) != FP_NORMAL) {
            flags |= 2u;
        }
    }
    return result;
}

std::uint32_t roundToInteger(float value, std::uint32_t mode, bool isUnsigned,
                             std::uint32_t& flags) {
    if (!std::isfinite(value)) {
        flags |= 16u;
        if (std::isnan(value)) {
            return isUnsigned ? 0xffffffffu : 0x7fffffffu;
        }
        if (std::signbit(value)) {
            return isUnsigned ? 0u : 0x80000000u;
        }
        return isUnsigned ? 0xffffffffu : 0x7fffffffu;
    }

    const long double input = static_cast<long double>(value);
    long double rounded = input;
    switch (mode) {
    case 0: {
        const long double floorValue = std::floor(input);
        const long double fraction = input - floorValue;
        if (fraction > 0.5L) {
            rounded = floorValue + 1.0L;
        } else if (fraction < 0.5L) {
            rounded = floorValue;
        } else {
            rounded = std::fmod(std::fabs(floorValue), 2.0L) == 0.0L
                    ? floorValue : floorValue + 1.0L;
        }
        break;
    }
    case 1: rounded = std::trunc(input); break;
    case 2: rounded = std::floor(input); break;
    case 3: rounded = std::ceil(input); break;
    case 4: {
        rounded = std::round(input);
        break;
    }
    default: break;
    }

    const long double minValue = isUnsigned ? 0.0L
                                           : static_cast<long double>(std::numeric_limits<std::int32_t>::min());
    const long double maxValue = isUnsigned ? 4294967295.0L
                                           : static_cast<long double>(std::numeric_limits<std::int32_t>::max());
    if (rounded < minValue || rounded > maxValue) {
        flags |= 16u;
        if (rounded < minValue) {
            return isUnsigned ? 0u : 0x80000000u;
        }
        return isUnsigned ? 0xffffffffu : 0x7fffffffu;
    }
    if (rounded != input) flags |= 1u;
    if (isUnsigned) {
        return static_cast<std::uint32_t>(rounded);
    }
    return static_cast<std::uint32_t>(static_cast<std::int32_t>(rounded));
}

float integerToFloat(std::uint32_t value, bool isUnsigned, std::uint32_t mode,
                     std::uint32_t& flags) {
    const std::int64_t signedValue = static_cast<std::int32_t>(value);
    const long double exact = isUnsigned
        ? static_cast<long double>(value)
        : static_cast<long double>(signedValue);
    float result;

    if (mode == 4) {
        result = roundFloatRmm(exact);
    } else {
        const int previous = std::fegetround();
        fexcept_t savedFlags{};
        std::fegetexceptflag(&savedFlags, FE_ALL_EXCEPT);
        std::fesetround(hostRoundingMode(mode));
        volatile long double source = exact;
        volatile float rounded = static_cast<float>(source);
        result = rounded;
        std::fesetround(previous);
        std::fesetexceptflag(&savedFlags, FE_ALL_EXCEPT);
    }

    if (static_cast<long double>(result) != exact) flags |= 1u;
    return result;
}

} // namespace

struct Cpu::Impl {
    explicit Impl(Chip selected) : chip(selected) {
        if (selected != Chip::M0 && selected != Chip::DSP1) {
            throw std::invalid_argument("unknown Bitling CPU chip");
        }
        flashSize = selected == Chip::M0 ? 64u * 1024u : 512u * 1024u;
        ramSize = selected == Chip::M0 ? 32u * 1024u : 256u * 1024u;
        flashImage.assign(flashSize, 0);
        initialRam.assign(ramSize, 0);
        reset();
    }

    Chip chip;
    std::size_t flashSize = 0;
    std::size_t ramSize = 0;
    std::vector<std::uint8_t> flashImage;
    std::vector<std::uint8_t> initialRam;
    std::vector<std::uint8_t> ram;
    std::array<std::uint32_t, 32> x{};
    std::array<std::uint32_t, 32> f{};
    std::uint32_t pc = 0;
    std::uint64_t cycleCount = 0;
    std::uint64_t retired = 0;
    std::uint32_t mstatus = 0;
    std::uint32_t mie = 0;
    std::uint32_t mtvec = 0;
    std::uint32_t mscratch = 0;
    std::uint32_t mepc = 0;
    std::uint32_t mcause = 0;
    std::uint32_t mtval = 0;
    std::uint32_t fflags = 0;
    std::uint32_t frm = 0;
    std::optional<std::uint32_t> lastFault;
    std::vector<DebugBreakpoint> debugBreakpoints;
    std::optional<DebugBreakpoint> hitBreakpoint;
    std::optional<std::uint32_t> skipBreakpointPc;
    bool loaded = false;

    bool isDsp() const { return chip == Chip::DSP1; }

    std::uint32_t misa() const {
        return 0x40000000u | (1u << ('I' - 'A')) | (isDsp() ? ((1u << ('M' - 'A')) | (1u << ('F' - 'A'))) : 0u);
    }

    void reset() {
        ram = initialRam;
        x.fill(0);
        f.fill(0);
        pc = 0;
        cycleCount = 0;
        retired = 0;
        mstatus = 0;
        mie = 0;
        mtvec = 0;
        mscratch = 0;
        mepc = 0;
        mcause = 0;
        mtval = 0;
        fflags = 0;
        frm = 0;
        lastFault.reset();
        hitBreakpoint.reset();
        skipBreakpointPc.reset();
        if (loaded) {
            pc = entryPoint;
        }
        x[2] = kRamBase + static_cast<std::uint32_t>(ramSize);
        x[2] &= ~std::uint32_t{15};
    }

    std::uint32_t entryPoint = 0;

    [[noreturn]] void trap(std::uint32_t cause, std::uint32_t value) const {
        throw Trap{cause, value};
    }

    bool inMmio(std::uint32_t address) const {
        return address >= kMmioBase && static_cast<std::uint64_t>(address) < kMmioEnd;
    }

    std::uint32_t alignmentCause(bool store) const { return store ? 6u : 4u; }

    std::uint32_t load(std::uint32_t address, unsigned width, bool instruction,
                       Mmio& io) {
        if (width == 0 || (address & (width - 1u)) != 0) {
            trap(instruction ? 0u : alignmentCause(false), address);
        }
        if (inMmio(address)) {
            std::uint32_t value = 0;
            if (instruction || width != 4 || !io.read(address, value)) {
                trap(instruction ? 1u : 5u, address);
            }
            return value;
        }
        const std::uint64_t end = static_cast<std::uint64_t>(address) + width;
        const std::uint64_t flashEnd = static_cast<std::uint64_t>(kFlashBase) + flashSize;
        const std::uint64_t ramEnd = static_cast<std::uint64_t>(kRamBase) + ramSize;
        const std::vector<std::uint8_t>* memory = nullptr;
        std::uint32_t base = 0;
        if (end <= flashEnd) {
            memory = &flashImage;
            base = kFlashBase;
        } else if (address >= kRamBase && end <= ramEnd) {
            memory = &ram;
            base = kRamBase;
        } else {
            trap(instruction ? 1u : 5u, address);
        }
        const std::size_t offset = static_cast<std::size_t>(address - base);
        std::uint32_t result = 0;
        for (unsigned i = 0; i < width; ++i) {
            result |= static_cast<std::uint32_t>((*memory)[offset + i]) << (i * 8u);
        }
        return result;
    }

    void store(std::uint32_t address, unsigned width, std::uint32_t value, Mmio& io) {
        if (width == 0 || (address & (width - 1u)) != 0) {
            trap(alignmentCause(true), address);
        }
        if (inMmio(address)) {
            if (width != 4 || !io.write(address, value)) {
                trap(7, address);
            }
            return;
        }
        const std::uint64_t end = static_cast<std::uint64_t>(address) + width;
        const std::uint64_t ramEnd = static_cast<std::uint64_t>(kRamBase) + ramSize;
        if (address < kRamBase || end > ramEnd) {
            trap(7, address);
        }
        const std::size_t offset = static_cast<std::size_t>(address - kRamBase);
        for (unsigned i = 0; i < width; ++i) {
            ram[offset + i] = static_cast<std::uint8_t>(value >> (i * 8u));
        }
    }

    std::uint32_t readCsr(std::uint16_t address) const {
        switch (address) {
        case kMstatus: return mstatus;
        case kMisa: return misa();
        case kMie: return mie;
        case kMtvec: return mtvec;
        case kMscratch: return mscratch;
        case kMepc: return mepc;
        case kMcause: return mcause;
        case kMtval: return mtval;
        case kMip: return 0;
        case kFflags: return fflags;
        case kFrm: return frm;
        case kFcsr: return (frm << 5) | fflags;
        case 0xb00: case 0xc00: return static_cast<std::uint32_t>(cycleCount);
        case 0xb80: case 0xc80: return static_cast<std::uint32_t>(cycleCount >> 32);
        case 0xb02: case 0xc02: return static_cast<std::uint32_t>(retired);
        case 0xb82: case 0xc82: return static_cast<std::uint32_t>(retired >> 32);
        default: return 0;
        }
    }

    bool csrExists(std::uint16_t address) const {
        switch (address) {
        case kMstatus: case kMisa: case kMie: case kMtvec: case kMscratch:
        case kMepc: case kMcause: case kMtval: case kMip:
        case 0xb00: case 0xb80: case 0xb02: case 0xb82:
        case 0xc00: case 0xc80: case 0xc02: case 0xc82:
            return true;
        case kFflags: case kFrm: case kFcsr:
            return isDsp();
        default:
            return false;
        }
    }

    bool csrReadOnly(std::uint16_t address) const {
        return address == kMisa || address == kMip
            || address == 0xc00 || address == 0xc80 || address == 0xc02 || address == 0xc82;
    }

    void writeCsr(std::uint16_t address, std::uint32_t value) {
        switch (address) {
        case kMstatus: {
            constexpr std::uint32_t writable = (1u << 3) | (1u << 7) | (3u << 11);
            mstatus = (mstatus & ~writable) | (value & writable);
            const std::uint32_t mpp = (mstatus >> 11) & 3u;
            if (mpp != 0 && mpp != 3) mstatus &= ~(3u << 11);
            break;
        }
        case kMie: mie = value; break;
        case kMtvec: mtvec = value & ~std::uint32_t{3}; break;
        case kMscratch: mscratch = value; break;
        case kMepc: mepc = value & ~std::uint32_t{3}; break;
        case kMcause: mcause = value; break;
        case kMtval: mtval = value; break;
        case 0xb00: cycleCount = (cycleCount & 0xffffffff00000000ull) | value; break;
        case 0xb80: cycleCount = (cycleCount & 0xffffffffull) | (static_cast<std::uint64_t>(value) << 32); break;
        case 0xb02: retired = (retired & 0xffffffff00000000ull) | value; break;
        case 0xb82: retired = (retired & 0xffffffffull) | (static_cast<std::uint64_t>(value) << 32); break;
        case kFflags: fflags = value & kFflagMask; break;
        case kFrm: frm = value & 7u; break;
        case kFcsr:
            frm = (value >> 5) & 7u;
            fflags = value & kFflagMask;
            break;
        default: break;
        }
    }

    void enterTrap(const Trap& exception, std::uint32_t faultPc) {
        mepc = faultPc & ~std::uint32_t{3};
        mcause = exception.cause;
        mtval = exception.value;
        lastFault = exception.cause;
        const std::uint32_t mieBit = (mstatus >> 3) & 1u;
        mstatus = (mstatus & ~(1u << 3)) | (mieBit << 7) | (3u << 11);
        pc = mtvec & ~std::uint32_t{3};
    }

    void addFpFlags(std::uint32_t flags) {
        fflags |= flags & kFflagMask;
    }

    void fpResult(unsigned rd, float value, std::uint32_t flags = 0) {
        f[rd] = canonicalFloatBits(value);
        addFpFlags(flags);
    }

    std::uint32_t getRm(std::uint32_t encoded, std::uint32_t inst) const {
        const std::uint32_t mode = encoded == 7u ? frm : encoded;
        if (mode > 4u) trap(2, inst);
        return mode;
    }

    void executeFloat(std::uint32_t inst, Mmio& io) {
        const unsigned opcode = inst & 0x7fu;
        const unsigned rd = (inst >> 7) & 31u;
        const unsigned funct3 = (inst >> 12) & 7u;
        const unsigned rs1 = (inst >> 15) & 31u;
        const unsigned rs2 = (inst >> 20) & 31u;
        const unsigned funct7 = (inst >> 25) & 0x7fu;
        const std::uint32_t rmField = funct3;

        if (!isDsp()) trap(2, inst);

        if (opcode == 0x07u) { // FLW
            if (funct3 != 2u) trap(2, inst);
            const std::uint32_t address = x[rs1] + signExtend(inst >> 20, 12);
            f[rd] = load(address, 4, false, io);
            return;
        }
        if (opcode == 0x27u) { // FSW
            if (funct3 != 2u) trap(2, inst);
            const std::uint32_t imm = ((inst >> 25) << 5) | ((inst >> 7) & 31u);
            const std::uint32_t address = x[rs1] + signExtend(imm, 12);
            store(address, 4, f[rs2], io);
            return;
        }

        if (opcode == 0x43u || opcode == 0x47u || opcode == 0x4bu || opcode == 0x4fu) {
            const unsigned fmt = (inst >> 25) & 3u;
            if (fmt != 0u) trap(2, inst);
            const unsigned rs3 = (inst >> 27) & 31u;
            const std::uint32_t mode = getRm(rmField, inst);
            const int previous = std::fegetround();
            fexcept_t savedHostFlags{};
            std::fegetexceptflag(&savedHostFlags, FE_ALL_EXCEPT);
            const int rounding = hostRoundingMode(mode);
            std::fesetround(rounding);
            std::feclearexcept(FE_ALL_EXCEPT);
            volatile float a = bitsFloat(f[rs1]);
            volatile float b = bitsFloat(f[rs2]);
            volatile float c = bitsFloat(f[rs3]);
            float result = 0.0f;
            if (opcode == 0x43u) result = std::fma(a, b, c);
            if (opcode == 0x47u) result = std::fma(a, b, -c);
            if (opcode == 0x4bu) result = std::fma(-a, b, c);
            if (opcode == 0x4fu) result = std::fma(-a, b, -c);
            const std::uint32_t flags = flagsFromHost(std::fetestexcept(FE_ALL_EXCEPT));
            if (mode == 4u) {
                const long double aExact = static_cast<long double>(bitsFloat(f[rs1]));
                const long double bExact = static_cast<long double>(bitsFloat(f[rs2]));
                const long double cExact = static_cast<long double>(bitsFloat(f[rs3]));
                long double exact = 0.0L;
                if (opcode == 0x43u) exact = std::fma(aExact, bExact, cExact);
                if (opcode == 0x47u) exact = std::fma(aExact, bExact, -cExact);
                if (opcode == 0x4bu) exact = std::fma(-aExact, bExact, cExact);
                if (opcode == 0x4fu) exact = std::fma(-aExact, bExact, -cExact);
                std::uint32_t rmmFlags = flags & (1u | 8u | 16u);
                result = roundRmmResult(exact, rmmFlags);
                fpResult(rd, result, rmmFlags);
            } else {
                fpResult(rd, result, flags);
            }
            std::fesetround(previous);
            std::fesetexceptflag(&savedHostFlags, FE_ALL_EXCEPT);
            return;
        }
        if (opcode != 0x53u) trap(2, inst);

        const float a = bitsFloat(f[rs1]);
        const float b = bitsFloat(f[rs2]);
        switch (funct7) {
        case 0x00: case 0x04: case 0x08: case 0x0c: {
            const std::uint32_t mode = getRm(rmField, inst);
            const int previous = std::fegetround();
            fexcept_t savedHostFlags{};
            std::fegetexceptflag(&savedHostFlags, FE_ALL_EXCEPT);
            std::fesetround(hostRoundingMode(mode));
            std::feclearexcept(FE_ALL_EXCEPT);
            volatile float va = a;
            volatile float vb = b;
            volatile float result = 0.0f;
            if (funct7 == 0x00) result = va + vb;
            if (funct7 == 0x04) result = va - vb;
            if (funct7 == 0x08) result = va * vb;
            if (funct7 == 0x0c) result = va / vb;
            const std::uint32_t flags = flagsFromHost(std::fetestexcept(FE_ALL_EXCEPT));
            const float finalValue = result;
            if (mode == 4u) {
                const long double aExact = static_cast<long double>(a);
                const long double bExact = static_cast<long double>(b);
                long double exact = 0.0L;
                if (funct7 == 0x00u) exact = aExact + bExact;
                if (funct7 == 0x04u) exact = aExact - bExact;
                if (funct7 == 0x08u) exact = aExact * bExact;
                if (funct7 == 0x0cu) exact = aExact / bExact;
                std::uint32_t rmmFlags = flags & (1u | 8u | 16u);
                const float rmmValue = roundRmmResult(exact, rmmFlags);
                fpResult(rd, rmmValue, rmmFlags);
            } else {
                fpResult(rd, finalValue, flags);
            }
            std::fesetround(previous);
            std::fesetexceptflag(&savedHostFlags, FE_ALL_EXCEPT);
            return;
        }
        case 0x2c: { // FSQRT.S
            if (rs2 != 0u) trap(2, inst);
            const std::uint32_t mode = getRm(rmField, inst);
            const int previous = std::fegetround();
            fexcept_t savedHostFlags{};
            std::fegetexceptflag(&savedHostFlags, FE_ALL_EXCEPT);
            std::fesetround(hostRoundingMode(mode));
            std::feclearexcept(FE_ALL_EXCEPT);
            volatile float source = a;
            volatile float result = std::sqrt(source);
            const std::uint32_t flags = flagsFromHost(std::fetestexcept(FE_ALL_EXCEPT));
            const float finalValue = result;
            if (mode == 4u) {
                std::uint32_t rmmFlags = flags & (1u | 16u);
                const float rmmValue = roundRmmResult(
                    std::sqrt(static_cast<long double>(a)), rmmFlags);
                fpResult(rd, rmmValue, rmmFlags);
            } else {
                fpResult(rd, finalValue, flags);
            }
            std::fesetround(previous);
            std::fesetexceptflag(&savedHostFlags, FE_ALL_EXCEPT);
            return;
        }
        case 0x10: { // FSGNJ.S, FSGNJN.S, FSGNJX.S
            if (funct3 > 2u) trap(2, inst);
            const std::uint32_t signA = f[rs1] & 0x80000000u;
            const std::uint32_t signB = f[rs2] & 0x80000000u;
            std::uint32_t sign = signB;
            if (funct3 == 1u) sign = ~signB;
            if (funct3 == 2u) sign = signA ^ signB;
            f[rd] = (f[rs1] & 0x7fffffffu) | (sign & 0x80000000u);
            return;
        }
        case 0x14: { // FMIN.S / FMAX.S
            if (funct3 > 1u) trap(2, inst);
            const bool nanA = isNanBits(f[rs1]);
            const bool nanB = isNanBits(f[rs2]);
            if (isSignalingNanBits(f[rs1]) || isSignalingNanBits(f[rs2])) {
                addFpFlags(16u);
            }
            if (nanA && nanB) {
                f[rd] = 0x7fc00000u;
            } else if (nanA) {
                f[rd] = f[rs2];
            } else if (nanB) {
                f[rd] = f[rs1];
            } else if (a == 0.0f && b == 0.0f) {
                const std::uint32_t sign = funct3 == 0u
                    ? ((f[rs1] | f[rs2]) & 0x80000000u)
                    : ((f[rs1] & f[rs2]) & 0x80000000u);
                f[rd] = sign;
            } else {
                const bool chooseA = funct3 == 0u ? a < b : a > b;
                f[rd] = chooseA ? f[rs1] : f[rs2];
            }
            return;
        }
        case 0x50: { // FLE.S, FLT.S, FEQ.S
            const bool nanA = isNanBits(f[rs1]);
            const bool nanB = isNanBits(f[rs2]);
            bool result = false;
            if (funct3 == 2u) result = !nanA && !nanB && a == b;
            else if (funct3 == 1u) result = !nanA && !nanB && a < b;
            else if (funct3 == 0u) result = !nanA && !nanB && a <= b;
            else trap(2, inst);
            if ((funct3 != 2u && (nanA || nanB))
                || isSignalingNanBits(f[rs1]) || isSignalingNanBits(f[rs2])) {
                addFpFlags(16u);
            }
            x[rd] = result ? 1u : 0u;
            return;
        }
        case 0x60: { // FCVT.W.S / FCVT.WU.S
            if (rs2 > 1u) trap(2, inst);
            const std::uint32_t mode = getRm(rmField, inst);
            std::uint32_t flags = 0;
            x[rd] = roundToInteger(a, mode, rs2 == 1u, flags);
            addFpFlags(flags);
            return;
        }
        case 0x68: { // FCVT.S.W / FCVT.S.WU
            if (rs2 > 1u) trap(2, inst);
            const std::uint32_t mode = getRm(rmField, inst);
            std::uint32_t flags = 0;
            const float converted = integerToFloat(x[rs1], rs2 == 1u, mode, flags);
            fpResult(rd, converted, flags);
            return;
        }
        case 0x70: { // FMV.X.W / FCLASS.S
            if (rs2 != 0u) trap(2, inst);
            if (funct3 == 0u) {
                x[rd] = f[rs1];
            } else if (funct3 == 1u) {
                const std::uint32_t bits = f[rs1];
                const std::uint32_t magnitude = bits & 0x7fffffffu;
                const bool negative = (bits & 0x80000000u) != 0;
                const bool nan = isNanBits(bits);
                const bool infinity = magnitude == 0x7f800000u;
                const bool zero = magnitude == 0;
                const bool subnormal = (magnitude & 0x7f800000u) == 0 && !zero;
                std::uint32_t classification = 0;
                if (infinity) classification = negative ? (1u << 0) : (1u << 7);
                else if (nan) classification = (bits & 0x00400000u) != 0 ? (1u << 9) : (1u << 8);
                else if (zero) classification = negative ? (1u << 3) : (1u << 4);
                else if (subnormal) classification = negative ? (1u << 2) : (1u << 5);
                else classification = negative ? (1u << 1) : (1u << 6);
                x[rd] = classification;
            } else {
                trap(2, inst);
            }
            return;
        }
        case 0x78: // FMV.W.X
            if (rs2 != 0u || funct3 != 0u) trap(2, inst);
            f[rd] = x[rs1];
            return;
        default:
            trap(2, inst);
        }

    }

    void execute(std::uint32_t inst, std::uint32_t instructionPc, Mmio& io) {
        const unsigned opcode = inst & 0x7fu;
        const unsigned rd = (inst >> 7) & 31u;
        const unsigned funct3 = (inst >> 12) & 7u;
        const unsigned rs1 = (inst >> 15) & 31u;
        const unsigned rs2 = (inst >> 20) & 31u;
        const unsigned funct7 = (inst >> 25) & 0x7fu;
        const std::uint32_t immI = signExtend(inst >> 20, 12);
        const std::uint32_t immS = signExtend(((inst >> 25) << 5) | ((inst >> 7) & 31u), 12);

        switch (opcode) {
        case 0x37: // LUI
            x[rd] = inst & 0xfffff000u;
            break;
        case 0x17: // AUIPC
            x[rd] = instructionPc + (inst & 0xfffff000u);
            break;
        case 0x6f: { // JAL
            const std::uint32_t imm = signExtend(
                ((inst >> 31) << 20) | (((inst >> 12) & 0xffu) << 12)
                | (((inst >> 20) & 1u) << 11) | (((inst >> 21) & 0x3ffu) << 1), 21);
            const std::uint32_t target = instructionPc + imm;
            if ((target & 3u) != 0u) trap(0, target);
            x[rd] = pc;
            pc = target;
            break;
        }
        case 0x67: // JALR
            if (funct3 != 0u) trap(2, inst);
            {
                const std::uint32_t target = (x[rs1] + immI) & ~std::uint32_t{1};
                if ((target & 3u) != 0u) trap(0, target);
                x[rd] = pc;
                pc = target;
            }
            break;
        case 0x63: { // Branch
            const std::uint32_t imm = signExtend(
                ((inst >> 31) << 12) | (((inst >> 7) & 1u) << 11)
                | (((inst >> 25) & 0x3fu) << 5) | (((inst >> 8) & 0xfu) << 1), 13);
            bool take = false;
            switch (funct3) {
            case 0: take = x[rs1] == x[rs2]; break;
            case 1: take = x[rs1] != x[rs2]; break;
            case 4: take = signedLess(x[rs1], x[rs2]) != 0; break;
            case 5: take = signedLess(x[rs1], x[rs2]) == 0; break;
            case 6: take = x[rs1] < x[rs2]; break;
            case 7: take = x[rs1] >= x[rs2]; break;
            default: trap(2, inst);
            }
            if (take) {
                const std::uint32_t target = instructionPc + imm;
                if ((target & 3u) != 0u) trap(0, target);
                pc = target;
            }
            break;
        }
        case 0x03: { // Integer load
            unsigned width = 0;
            bool sign = false;
            switch (funct3) {
            case 0: width = 1; sign = true; break;
            case 1: width = 2; sign = true; break;
            case 2: width = 4; sign = true; break;
            case 4: width = 1; break;
            case 5: width = 2; break;
            default: trap(2, inst);
            }
            const std::uint32_t value = load(x[rs1] + immI, width, false, io);
            x[rd] = sign && width == 1 ? signExtend(value, 8)
                  : sign && width == 2 ? signExtend(value, 16) : value;
            break;
        }
        case 0x23: { // Integer store
            unsigned width = 0;
            if (funct3 == 0u) width = 1;
            else if (funct3 == 1u) width = 2;
            else if (funct3 == 2u) width = 4;
            else trap(2, inst);
            store(x[rs1] + immS, width, x[rs2], io);
            break;
        }
        case 0x13: { // OP-IMM
            switch (funct3) {
            case 0: x[rd] = x[rs1] + immI; break;
            case 2: x[rd] = signedLess(x[rs1], immI); break;
            case 3: x[rd] = x[rs1] < immI; break;
            case 4: x[rd] = x[rs1] ^ immI; break;
            case 6: x[rd] = x[rs1] | immI; break;
            case 7: x[rd] = x[rs1] & immI; break;
            case 1:
                if (funct7 != 0u) trap(2, inst);
                x[rd] = x[rs1] << (rs2 & 31u);
                break;
            case 5:
                if (funct7 == 0u) x[rd] = x[rs1] >> (rs2 & 31u);
                else if (funct7 == 0x20u) x[rd] = arithmeticShiftRight(x[rs1], rs2);
                else trap(2, inst);
                break;
            }
            break;
        }
        case 0x33: { // OP / M
            if (funct7 == 1u) {
                if (!isDsp()) trap(2, inst);
                const std::int32_t a = std::bit_cast<std::int32_t>(x[rs1]);
                const std::int32_t b = std::bit_cast<std::int32_t>(x[rs2]);
                switch (funct3) {
                case 0: x[rd] = x[rs1] * x[rs2]; break;
                case 1: x[rd] = static_cast<std::uint32_t>(
                            (static_cast<std::uint64_t>(static_cast<std::int64_t>(a) * static_cast<std::int64_t>(b))) >> 32); break;
                case 2: x[rd] = static_cast<std::uint32_t>(
                            (static_cast<std::uint64_t>(static_cast<std::int64_t>(a)
                                * static_cast<std::int64_t>(static_cast<std::uint32_t>(x[rs2])))) >> 32); break;
                case 3: x[rd] = static_cast<std::uint32_t>(
                            (static_cast<std::uint64_t>(x[rs1]) * x[rs2]) >> 32); break;
                case 4:
                    if (x[rs2] == 0) x[rd] = 0xffffffffu;
                    else if (x[rs1] == 0x80000000u && x[rs2] == 0xffffffffu) x[rd] = x[rs1];
                    else x[rd] = static_cast<std::uint32_t>(a / b);
                    break;
                case 5: x[rd] = x[rs2] == 0 ? 0xffffffffu : x[rs1] / x[rs2]; break;
                case 6:
                    if (x[rs2] == 0) x[rd] = x[rs1];
                    else if (x[rs1] == 0x80000000u && x[rs2] == 0xffffffffu) x[rd] = 0;
                    else x[rd] = static_cast<std::uint32_t>(a % b);
                    break;
                case 7: x[rd] = x[rs2] == 0 ? x[rs1] : x[rs1] % x[rs2]; break;
                }
                break;
            }
            switch (funct3) {
            case 0:
                if (funct7 == 0u) x[rd] = x[rs1] + x[rs2];
                else if (funct7 == 0x20u) x[rd] = x[rs1] - x[rs2];
                else trap(2, inst);
                break;
            case 1: if (funct7 != 0u) trap(2, inst); x[rd] = x[rs1] << (x[rs2] & 31u); break;
            case 2: if (funct7 != 0u) trap(2, inst); x[rd] = signedLess(x[rs1], x[rs2]); break;
            case 3: if (funct7 != 0u) trap(2, inst); x[rd] = x[rs1] < x[rs2]; break;
            case 4: if (funct7 != 0u) trap(2, inst); x[rd] = x[rs1] ^ x[rs2]; break;
            case 5:
                if (funct7 == 0u) x[rd] = x[rs1] >> (x[rs2] & 31u);
                else if (funct7 == 0x20u) x[rd] = arithmeticShiftRight(x[rs1], x[rs2]);
                else trap(2, inst);
                break;
            case 6: if (funct7 != 0u) trap(2, inst); x[rd] = x[rs1] | x[rs2]; break;
            case 7: if (funct7 != 0u) trap(2, inst); x[rd] = x[rs1] & x[rs2]; break;
            }
            break;
        }
        case 0x0f: // FENCE / FENCE.I: no data cache in the virtual CPU.
            if (funct3 > 1u) trap(2, inst);
            break;
        case 0x07: case 0x27: case 0x43: case 0x47: case 0x4b: case 0x4f: case 0x53:
            executeFloat(inst, io);
            break;
        case 0x73: { // SYSTEM / CSR
            if (funct3 == 0u) {
                if (inst == 0x00000073u) trap(11, 0); // ECALL from M mode
                if (inst == 0x00100073u) trap(3, instructionPc);
                if (inst == 0x10500073u) break; // WFI is a no-op in a cycle-budgeted simulator.
                if (inst == 0x30200073u) { // MRET
                    pc = mepc;
                    const std::uint32_t mpie = (mstatus >> 7) & 1u;
                    mstatus = (mstatus & ~((1u << 3) | (1u << 7) | (3u << 11)))
                            | (mpie << 3) | (1u << 7);
                    break;
                }
                trap(2, inst);
            }
            if (funct3 == 4u) trap(2, inst);
            const std::uint16_t address = static_cast<std::uint16_t>(inst >> 20);
            if (!csrExists(address)) trap(2, inst);
            const std::uint32_t oldValue = readCsr(address);
            const bool immediate = (funct3 & 4u) != 0;
            const std::uint32_t source = immediate ? rs1 : x[rs1];
            bool writes = true;
            std::uint32_t newValue = source;
            switch (funct3 & 3u) {
            case 1: break; // CSRRW
            case 2: writes = source != 0; newValue = oldValue | source; break;
            case 3: writes = source != 0; newValue = oldValue & ~source; break;
            default: trap(2, inst);
            }
            if (writes && csrReadOnly(address)) trap(2, inst);
            if (writes) writeCsr(address, newValue);
            if (rd != 0u) x[rd] = oldValue;
            break;
        }
        default:
            trap(2, inst);
        }
        x[0] = 0;
    }

    void step(Mmio& io) {
        const std::uint32_t instructionPc = pc;
        try {
            if ((instructionPc & 3u) != 0u) trap(0, instructionPc);
            const std::uint32_t inst = load(instructionPc, 4, true, io);
            pc = instructionPc + 4u;
            execute(inst, instructionPc, io);
            x[0] = 0;
            ++retired;
        } catch (const Trap& exception) {
            enterTrap(exception, instructionPc);
        }
    }

    std::optional<DebugBreakpoint> breakpointAt(std::uint32_t address) const {
        for (const auto& breakpoint : debugBreakpoints) {
            if (breakpoint.address == address) return breakpoint;
        }
        return std::nullopt;
    }

    void run(std::uint32_t budget, Mmio& io) {
        if (debugBreakpoints.empty()) {
            for (std::uint32_t i = 0; i < budget; ++i) {
                ++cycleCount;
                step(io);
            }
            return;
        }

        for (std::uint32_t i = 0; i < budget; ++i) {
            bool bypass = false;
            if (skipBreakpointPc) {
                bypass = *skipBreakpointPc == pc;
                skipBreakpointPc.reset();
                hitBreakpoint.reset();
            }
            if (!bypass) {
                if (const auto breakpoint = breakpointAt(pc)) {
                    hitBreakpoint = breakpoint;
                    skipBreakpointPc = pc;
                    return;
                }
            }

            ++cycleCount;
            step(io);

            if (const auto breakpoint = breakpointAt(pc)) {
                hitBreakpoint = breakpoint;
                skipBreakpointPc = pc;
                return;
            }
        }
    }

    void debugStep(Mmio& io) {
        hitBreakpoint.reset();
        skipBreakpointPc.reset();
        ++cycleCount;
        step(io);
        if (!debugBreakpoints.empty()) {
            if (const auto breakpoint = breakpointAt(pc)) {
                hitBreakpoint = breakpoint;
                skipBreakpointPc = pc;
            }
        }
    }

    std::uint32_t readPublicCsr(std::uint16_t address) const {
        if (!csrExists(address)) throw std::out_of_range("unsupported Bitling CPU CSR");
        return readCsr(address);
    }

    void parseAndLoad(std::span<const std::uint8_t> image,
                      std::vector<std::uint8_t>& newFlash,
                      std::vector<std::uint8_t>& newRam,
                      std::uint32_t& newEntry) const {
        if (image.empty()) throw std::invalid_argument("firmware image is empty");
        newFlash.assign(flashSize, 0);
        newRam.assign(ramSize, 0);
        newEntry = 0;

        const bool isElf = image.size() >= 4 && image[0] == 0x7fu
                        && image[1] == 'E' && image[2] == 'L' && image[3] == 'F';
        if (!isElf) {
            if (image.size() > flashSize) throw std::invalid_argument("raw firmware exceeds flash size");
            std::copy(image.begin(), image.end(), newFlash.begin());
            return;
        }

        if (image.size() < 52 || image[4] != 1u || image[5] != 1u
            || image[6] != 1u || readLe16(image, 16) != 2u
            || readLe16(image, 18) != 243u || readLe32(image, 20) != 1u
            || readLe16(image, 40) != 52u) {
            throw std::invalid_argument("invalid ELF32 little-endian RISC-V executable header");
        }
        const std::uint32_t entry = readLe32(image, 24);
        const std::uint32_t phoff = readLe32(image, 28);
        const std::uint16_t phentsize = readLe16(image, 42);
        const std::uint16_t phnum = readLe16(image, 44);
        if (phentsize < 32u || phnum == 0u
            || static_cast<std::uint64_t>(phoff) + static_cast<std::uint64_t>(phentsize) * phnum > image.size()) {
            throw std::invalid_argument("invalid ELF program header table");
        }

        bool hasLoad = false;
        bool entryExecutable = false;
        for (std::uint16_t i = 0; i < phnum; ++i) {
            const std::size_t offset = static_cast<std::size_t>(phoff) + static_cast<std::size_t>(i) * phentsize;
            if (readLe32(image, offset) != 1u) continue; // PT_LOAD
            const std::uint32_t fileOffset = readLe32(image, offset + 4);
            const std::uint32_t virtualAddress = readLe32(image, offset + 8);
            const std::uint32_t physicalAddress = readLe32(image, offset + 12);
            const std::uint32_t fileSize = readLe32(image, offset + 16);
            const std::uint32_t memorySize = readLe32(image, offset + 20);
            const std::uint32_t flags = readLe32(image, offset + 24);
            const std::uint32_t alignment = readLe32(image, offset + 28);
            if (fileSize > memorySize
                || static_cast<std::uint64_t>(fileOffset) + fileSize > image.size()
                || static_cast<std::uint64_t>(virtualAddress) + memorySize > 0x100000000ull
                || (alignment > 1u && ((alignment & (alignment - 1u)) != 0u
                    || (virtualAddress % alignment) != (fileOffset % alignment)))) {
                throw std::invalid_argument("invalid ELF load segment");
            }
            if (memorySize == 0) continue;
            const auto mapRange = [this, &newFlash, &newRam](std::uint32_t address,
                                                              std::uint32_t size) {
                const std::uint64_t end = static_cast<std::uint64_t>(address) + size;
                if (address < flashSize && end <= flashSize) {
                    return std::pair{&newFlash, static_cast<std::size_t>(address)};
                }
                if (address >= kRamBase
                    && end <= static_cast<std::uint64_t>(kRamBase) + ramSize) {
                    return std::pair{&newRam, static_cast<std::size_t>(address - kRamBase)};
                }
                throw std::invalid_argument("ELF load segment is outside flash and SRAM");
            };

            // p_paddr is the load address (LMA); p_vaddr is where the segment
            // is used at runtime. Keep load bytes in their physical image and
            // separately initialize the runtime image when the addresses differ.
            const std::uint32_t loadAddress = physicalAddress == 0u
                ? virtualAddress : physicalAddress;
            const auto [runtimeMemory, runtimeOffset] = mapRange(virtualAddress, memorySize);
            if (fileSize != 0) {
                const auto [loadMemory, loadOffset] = mapRange(loadAddress, fileSize);
                std::copy_n(image.begin() + fileOffset, fileSize,
                            loadMemory->begin() + static_cast<std::ptrdiff_t>(loadOffset));
                if (loadAddress != virtualAddress) {
                    std::copy_n(image.begin() + fileOffset, fileSize,
                                runtimeMemory->begin() + static_cast<std::ptrdiff_t>(runtimeOffset));
                }
            }
            std::fill(runtimeMemory->begin() + static_cast<std::ptrdiff_t>(runtimeOffset + fileSize),
                      runtimeMemory->begin() + static_cast<std::ptrdiff_t>(runtimeOffset + memorySize), 0);
            hasLoad = true;
            if ((flags & 1u) != 0u && entry >= virtualAddress
                && static_cast<std::uint64_t>(entry) < static_cast<std::uint64_t>(virtualAddress) + fileSize) {
                entryExecutable = true;
            }
        }
        if (!hasLoad || !entryExecutable || (entry & 3u) != 0u) {
            throw std::invalid_argument("ELF has no valid executable entry segment");
        }
        newEntry = entry;
    }
};

Cpu::Cpu(Chip chip) : impl_(std::make_unique<Impl>(chip)) {}
Cpu::~Cpu() = default;
Cpu::Cpu(Cpu&&) noexcept = default;
Cpu& Cpu::operator=(Cpu&&) noexcept = default;

void Cpu::flash(std::span<const std::uint8_t> image) {
    std::vector<std::uint8_t> flashImage;
    std::vector<std::uint8_t> initialRam;
    std::uint32_t entry = 0;
    impl_->parseAndLoad(image, flashImage, initialRam, entry);
    impl_->flashImage = std::move(flashImage);
    impl_->initialRam = std::move(initialRam);
    impl_->entryPoint = entry;
    impl_->loaded = true;
    impl_->reset();
}

void Cpu::reset() { impl_->reset(); }

void Cpu::run(std::uint32_t cycles, Mmio& io) {
    impl_->run(cycles, io);
}

std::uint64_t Cpu::cycles() const { return impl_->cycleCount; }
std::uint32_t Cpu::pc() const { return impl_->pc; }
std::optional<std::uint32_t> Cpu::fault() const { return impl_->lastFault; }

std::uint32_t Cpu::reg(std::size_t index) const {
    if (index >= impl_->x.size()) throw std::out_of_range("integer register index");
    return index == 0 ? 0 : impl_->x[index];
}

std::uint32_t Cpu::freg(std::size_t index) const {
    if (index >= impl_->f.size()) throw std::out_of_range("floating register index");
    return impl_->f[index];
}

std::uint32_t Cpu::csr(std::uint16_t address) const { return impl_->readPublicCsr(address); }

std::size_t Cpu::debugRegisterCount() const noexcept {
    return impl_->isDsp() ? 68u : 33u;
}

bool Cpu::readDebugRegisters(std::span<std::uint32_t> registers) const {
    if (registers.size() != debugRegisterCount()) return false;
    std::copy(impl_->x.begin(), impl_->x.end(), registers.begin());
    registers[0] = 0;
    registers[32] = impl_->pc;
    if (impl_->isDsp()) {
        std::copy(impl_->f.begin(), impl_->f.end(), registers.begin() + 33);
        registers[65] = impl_->fflags;
        registers[66] = impl_->frm;
        registers[67] = (impl_->frm << 5) | impl_->fflags;
    }
    return true;
}

bool Cpu::writeDebugRegisters(std::span<const std::uint32_t> registers) {
    if (registers.size() != debugRegisterCount()) return false;

    std::uint32_t newFflags = impl_->fflags;
    std::uint32_t newFrm = impl_->frm;
    if (impl_->isDsp()) {
        const std::uint32_t requestedFflags = registers[65] & kFflagMask;
        const std::uint32_t requestedFrm = registers[66] & 7u;
        const std::uint32_t requestedFcsr = registers[67] & 0xffu;
        const std::uint32_t oldFcsr = (impl_->frm << 5) | impl_->fflags;
        const bool flagsChanged = requestedFflags != impl_->fflags;
        const bool frmChanged = requestedFrm != impl_->frm;
        const bool fcsrChanged = requestedFcsr != oldFcsr;
        const bool aliasesAgree = requestedFcsr == ((requestedFrm << 5) | requestedFflags);

        if (aliasesAgree || !fcsrChanged) {
            newFflags = requestedFflags;
            newFrm = requestedFrm;
        } else if (!flagsChanged && !frmChanged) {
            newFflags = requestedFcsr & kFflagMask;
            newFrm = (requestedFcsr >> 5) & 7u;
        } else {
            return false;
        }
    }

    const std::uint32_t oldPc = impl_->pc;
    std::copy(registers.begin(), registers.begin() + 32, impl_->x.begin());
    impl_->x[0] = 0;
    impl_->pc = registers[32];
    if (impl_->isDsp()) {
        std::copy(registers.begin() + 33, registers.begin() + 65, impl_->f.begin());
        impl_->fflags = newFflags;
        impl_->frm = newFrm;
    }
    if (impl_->pc != oldPc) {
        impl_->hitBreakpoint.reset();
        impl_->skipBreakpointPc.reset();
    }
    return true;
}

bool Cpu::readDebugMemory(std::uint32_t address,
                          std::span<std::uint8_t> bytes) const {
    if (bytes.empty()) return true;
    if (bytes.size() > 0x100000000ull) return false;
    const std::uint64_t end = static_cast<std::uint64_t>(address) + bytes.size();
    if (end > 0x100000000ull) return false;

    const std::vector<std::uint8_t>* memory = nullptr;
    std::size_t offset = 0;
    if (address < impl_->flashSize && end <= impl_->flashSize) {
        memory = &impl_->flashImage;
        offset = address;
    } else if (address >= kRamBase
               && end <= static_cast<std::uint64_t>(kRamBase) + impl_->ramSize) {
        memory = &impl_->ram;
        offset = static_cast<std::size_t>(address - kRamBase);
    } else {
        return false;
    }
    std::copy_n(memory->begin() + static_cast<std::ptrdiff_t>(offset),
                bytes.size(), bytes.begin());
    return true;
}

bool Cpu::writeDebugMemory(std::uint32_t address,
                           std::span<const std::uint8_t> bytes) {
    if (bytes.empty()) return true;
    if (bytes.size() > 0x100000000ull) return false;
    const std::uint64_t end = static_cast<std::uint64_t>(address) + bytes.size();
    if (address < kRamBase
        || end > static_cast<std::uint64_t>(kRamBase) + impl_->ramSize) {
        return false;
    }
    std::copy(bytes.begin(), bytes.end(),
              impl_->ram.begin() + static_cast<std::ptrdiff_t>(address - kRamBase));
    return true;
}

bool Cpu::addDebugBreakpoint(DebugBreakpoint breakpoint) {
    if (breakpoint.length == 0 || (breakpoint.address & 3u) != 0u
        || static_cast<std::uint64_t>(breakpoint.address) + breakpoint.length > 0x100000000ull
        || (breakpoint.kind != DebugBreakpoint::Kind::Software
            && breakpoint.kind != DebugBreakpoint::Kind::Hardware)) {
        return false;
    }
    if (std::find(impl_->debugBreakpoints.begin(), impl_->debugBreakpoints.end(),
                  breakpoint) == impl_->debugBreakpoints.end()) {
        impl_->debugBreakpoints.push_back(breakpoint);
    }
    impl_->hitBreakpoint.reset();
    impl_->skipBreakpointPc.reset();
    return true;
}

bool Cpu::removeDebugBreakpoint(DebugBreakpoint breakpoint) {
    const auto found = std::find(impl_->debugBreakpoints.begin(),
                                 impl_->debugBreakpoints.end(), breakpoint);
    if (found == impl_->debugBreakpoints.end()) return false;
    impl_->debugBreakpoints.erase(found);
    impl_->hitBreakpoint.reset();
    impl_->skipBreakpointPc.reset();
    return true;
}

void Cpu::clearDebugBreakpoints() {
    impl_->debugBreakpoints.clear();
    impl_->hitBreakpoint.reset();
    impl_->skipBreakpointPc.reset();
}

std::optional<DebugBreakpoint> Cpu::debugBreakpointHit() const {
    return impl_->hitBreakpoint;
}

void Cpu::debugStep(Mmio& io) { impl_->debugStep(io); }

} // namespace bitling
