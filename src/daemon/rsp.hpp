#pragma once

#include <cstdint>
#include <functional>
#include <span>
#include <vector>

namespace bitling {

enum class RspBreakpoint { Software, Hardware };

// Callbacks run on the RSP socket thread. Adapters must serialize them with
// simulation work (for example, by dispatching through the daemon executor).
struct RspCallbacks {
    // Registers are 32-bit values in GDB's RISC-V order:
    // x0..x31,pc,[f0..f31,fflags,frm,fcsr].
    std::function<std::vector<std::uint32_t>()> read_registers;
    std::function<bool(std::span<const std::uint32_t>)> write_registers;

    // Debug physical memory access; MMIO side effects are not implied.
    std::function<bool(std::uint32_t, std::span<std::uint8_t>)> read_memory;
    std::function<bool(std::uint32_t, std::span<const std::uint8_t>)> write_memory;

    // halt stops execution at an instruction boundary. resume starts target
    // execution; step performs one attempted instruction and leaves the target
    // stopped; is_stopped reports whether the target has stopped.
    std::function<bool()> halt;
    std::function<bool()> resume;
    std::function<bool()> step;
    std::function<bool()> is_stopped;
    // RSP signal number for the most recent stop (normally SIGTRAP, 5).
    std::function<std::uint8_t()> stop_signal;

    std::function<bool(RspBreakpoint, std::uint32_t, std::uint32_t)>
        insert_breakpoint;
    std::function<bool(RspBreakpoint, std::uint32_t, std::uint32_t)>
        remove_breakpoint;
};

// Runs one RSP session over an already accepted connected socket. The daemon
// owns the loopback-only listener, opt-in lifecycle, and socket lifetime.
// The target is halted when the accepted session begins, not while listening.
class RspServer {
public:
    explicit RspServer(RspCallbacks callbacks);

    // Does not close accepted_socket.
    void run(int accepted_socket);

private:
    RspCallbacks callbacks_;
};

} // namespace bitling
