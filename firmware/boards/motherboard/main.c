#include <stdint.h>

#include "bitling_system.h"

#define MSTATUS_MIE (UINT32_C(1) << 3)
#define MSTATUS_MPIE (UINT32_C(1) << 7)
#define MSTATUS_MPP_MASK (UINT32_C(3) << 11)
#define MSTATUS_MPP_S (UINT32_C(1) << 11)
#define MIE_MTIE (UINT32_C(1) << 7)
#define MIDELEG_STIP BITLING_MIP_STIP_BIT
#define SSTATUS_SIE (UINT32_C(1) << 1)
#define SIE_STIE BITLING_MIP_STIP_BIT
#define MEDELEG_PAGE_FAULTS ((UINT32_C(1) << 12) | \
                             (UINT32_C(1) << 13) | \
                             (UINT32_C(1) << 15))
#define TIMER_PERIOD_TICKS UINT64_C(960)
#define RF_PERIOD_TICKS UINT64_C(48000)
#define LINE_CAPACITY UINT32_C(64)
#define UART_PORTS UINT32_C(2)
#define UART0_INDEX UINT32_C(0)
#define UART1_INDEX UINT32_C(1)
#define RF_REST_NOTE UINT8_C(0xff)

#define SAVE_TRAP_REGISTERS \
    "addi sp, sp, -128\n" \
    "sw ra,   0(sp)\n" \
    "sw gp,   4(sp)\n" \
    "sw tp,   8(sp)\n" \
    "sw t0,  12(sp)\n" \
    "sw t1,  16(sp)\n" \
    "sw t2,  20(sp)\n" \
    "sw s0,  24(sp)\n" \
    "sw s1,  28(sp)\n" \
    "sw a0,  32(sp)\n" \
    "sw a1,  36(sp)\n" \
    "sw a2,  40(sp)\n" \
    "sw a3,  44(sp)\n" \
    "sw a4,  48(sp)\n" \
    "sw a5,  52(sp)\n" \
    "sw a6,  56(sp)\n" \
    "sw a7,  60(sp)\n" \
    "sw s2,  64(sp)\n" \
    "sw s3,  68(sp)\n" \
    "sw s4,  72(sp)\n" \
    "sw s5,  76(sp)\n" \
    "sw s6,  80(sp)\n" \
    "sw s7,  84(sp)\n" \
    "sw s8,  88(sp)\n" \
    "sw s9,  92(sp)\n" \
    "sw s10, 96(sp)\n" \
    "sw s11,100(sp)\n" \
    "sw t3, 104(sp)\n" \
    "sw t4, 108(sp)\n" \
    "sw t5, 112(sp)\n" \
    "sw t6, 116(sp)\n"

#define RESTORE_TRAP_REGISTERS \
    "lw ra,   0(sp)\n" \
    "lw gp,   4(sp)\n" \
    "lw tp,   8(sp)\n" \
    "lw t0,  12(sp)\n" \
    "lw t1,  16(sp)\n" \
    "lw t2,  20(sp)\n" \
    "lw s0,  24(sp)\n" \
    "lw s1,  28(sp)\n" \
    "lw a0,  32(sp)\n" \
    "lw a1,  36(sp)\n" \
    "lw a2,  40(sp)\n" \
    "lw a3,  44(sp)\n" \
    "lw a4,  48(sp)\n" \
    "lw a5,  52(sp)\n" \
    "lw a6,  56(sp)\n" \
    "lw a7,  60(sp)\n" \
    "lw s2,  64(sp)\n" \
    "lw s3,  68(sp)\n" \
    "lw s4,  72(sp)\n" \
    "lw s5,  76(sp)\n" \
    "lw s6,  80(sp)\n" \
    "lw s7,  84(sp)\n" \
    "lw s8,  88(sp)\n" \
    "lw s9,  92(sp)\n" \
    "lw s10, 96(sp)\n" \
    "lw s11,100(sp)\n" \
    "lw t3, 104(sp)\n" \
    "lw t4, 108(sp)\n" \
    "lw t5, 112(sp)\n" \
    "lw t6, 116(sp)\n" \
    "addi sp, sp, 128\n"

static uint32_t root_page_table[1024] __attribute__((aligned(4096)));
static uint32_t flash_page_table[1024] __attribute__((aligned(4096)));
static uint8_t machine_trap_stack[1024] __attribute__((aligned(16)));
static uint8_t supervisor_trap_stack[1024] __attribute__((aligned(16)));
static uint32_t sector_words[BITLING_BLOCK_SECTOR_WORDS];
static uint32_t boot_count;
static uint32_t storage_ok;
static uint32_t rf_frequency_hz = BITLING_RF_DEFAULT_FREQUENCY_HZ;
static uint32_t rf_enabled = 1;
static uint32_t manual_note_enabled;
static uint32_t tx_sequence;
static uint32_t phrase_index;
static uint32_t tx_packets;
static uint64_t next_rf_tick;
static char command_lines[UART_PORTS][LINE_CAPACITY];
static uint32_t command_lengths[UART_PORTS];

static inline uint32_t reg32(uint32_t address)
{
    return BITLING_REG32(address);
}

static inline uint32_t read_mcause(void)
{
    uint32_t value;
    __asm__ volatile("csrr %0, mcause" : "=r"(value));
    return value;
}

static inline uint32_t read_scause(void)
{
    uint32_t value;
    __asm__ volatile("csrr %0, scause" : "=r"(value));
    return value;
}

static void supervisor_main(void);

static inline uint32_t read_mepc(void)
{
    uint32_t value;
    __asm__ volatile("csrr %0, mepc" : "=r"(value));
    return value;
}

static inline void write_mepc(uint32_t value)
{
    __asm__ volatile("csrw mepc, %0" :: "r"(value) : "memory");
}

static inline void set_mip_stip(void)
{
    const uint32_t mask = BITLING_MIP_STIP_BIT;
    __asm__ volatile("csrs mip, %0" :: "r"(mask) : "memory");
}

static inline void clear_mip_stip(void)
{
    const uint32_t mask = BITLING_MIP_STIP_BIT;
    __asm__ volatile("csrc mip, %0" :: "r"(mask) : "memory");
}

static uint64_t read_clint_time(void)
{
    uint32_t high_before;
    uint32_t high_after;
    uint32_t low;
    do {
        high_before = reg32(BITLING_CLINT_MTIME_HIGH);
        low = reg32(BITLING_CLINT_MTIME_LOW);
        high_after = reg32(BITLING_CLINT_MTIME_HIGH);
    } while (high_before != high_after);
    return ((uint64_t)high_after << 32) | low;
}

static void write_clint_compare(uint64_t value)
{
    BITLING_REG32(BITLING_CLINT_MTIMECMP_HIGH) = UINT32_MAX;
    BITLING_REG32(BITLING_CLINT_MTIMECMP_LOW) = (uint32_t)value;
    BITLING_REG32(BITLING_CLINT_MTIMECMP_HIGH) = (uint32_t)(value >> 32);
}

__attribute__((used, noinline)) static void machine_trap_dispatch(void)
{
    uint32_t cause = read_mcause();
    if (cause == UINT32_C(0x80000007)) {
        write_clint_compare(read_clint_time() + TIMER_PERIOD_TICKS);
        set_mip_stip();
    } else if (cause == UINT32_C(9)) {
        /* S-mode uses ecall as its small SBI hook to acknowledge STIP. */
        clear_mip_stip();
        write_mepc(read_mepc() + UINT32_C(4));
    } else {
        for (;;) {
            __asm__ volatile("wfi");
        }
    }
}

__attribute__((naked)) static void machine_trap(void)
{
    __asm__ volatile(
        "csrrw sp, mscratch, sp\n"
        SAVE_TRAP_REGISTERS
        "call machine_trap_dispatch\n"
        RESTORE_TRAP_REGISTERS
        "csrrw sp, mscratch, sp\n"
        "mret\n");
}

__attribute__((used, noinline)) static void supervisor_trap_dispatch(void)
{
    if (read_scause() == UINT32_C(0x80000005)) {
        /* M-mode clears the machine-owned STIP source through its SBI hook. */
        __asm__ volatile("ecall" ::: "memory");
    } else {
        for (;;) {
            __asm__ volatile("wfi");
        }
    }
}

__attribute__((naked)) static void supervisor_trap(void)
{
    __asm__ volatile(
        "csrrw sp, sscratch, sp\n"
        SAVE_TRAP_REGISTERS
        "call supervisor_trap_dispatch\n"
        RESTORE_TRAP_REGISTERS
        "csrrw sp, sscratch, sp\n"
        "sret\n");
}

static uint32_t pte_leaf(uint32_t physical, uint32_t flags)
{
    return ((physical >> 12) << 10) | flags;
}

static uint32_t pte_table(uint32_t physical)
{
    return ((physical >> 12) << 10) | UINT32_C(1);
}

static void setup_sv32_identity_map(void)
{
    for (uint32_t i = 0; i < 1024; ++i) {
        root_page_table[i] = 0;
        flash_page_table[i] = 0;
    }

    const uint32_t valid_read_exec = UINT32_C(0x00cb);
    const uint32_t valid_read_write_exec = UINT32_C(0x00cf);
    const uint32_t valid_read_write = UINT32_C(0x00c7);

    /* Map the SOC1's 2 MiB flash with 4 KiB identity pages. */
    root_page_table[0] = pte_table((uint32_t)(uintptr_t)flash_page_table);
    for (uint32_t page = 0; page < 512; ++page) {
        uint32_t physical = page << 12;
        flash_page_table[page] = pte_leaf(physical, valid_read_exec);
    }
    root_page_table[128] = pte_leaf(UINT32_C(0x20000000),
                                    valid_read_write_exec);
    root_page_table[129] = pte_leaf(UINT32_C(0x20400000),
                                    valid_read_write_exec);
    root_page_table[256] = pte_leaf(UINT32_C(0x40000000), valid_read_write);
}

__attribute__((noreturn)) static void enter_supervisor(void)
{
    uint32_t mstatus;
    uint32_t satp = UINT32_C(0x80000000) |
        ((uint32_t)(uintptr_t)root_page_table >> 12);

    __asm__ volatile("csrr %0, mstatus" : "=r"(mstatus));
    mstatus &= ~MSTATUS_MPP_MASK;
    mstatus |= MSTATUS_MPP_S | MSTATUS_MPIE | MSTATUS_MIE;

    uint32_t machine_stack_top =
        (uint32_t)(uintptr_t)(machine_trap_stack + sizeof(machine_trap_stack));
    __asm__ volatile("csrw mscratch, %0" :: "r"(machine_stack_top));
    __asm__ volatile("csrw mtvec, %0" :: "r"((uint32_t)(uintptr_t)machine_trap));
    __asm__ volatile("csrw mideleg, %0" :: "r"(MIDELEG_STIP));
    __asm__ volatile("csrw medeleg, %0" :: "r"(MEDELEG_PAGE_FAULTS));
    __asm__ volatile("csrw mie, %0" :: "r"(MIE_MTIE));
    write_clint_compare(read_clint_time() + TIMER_PERIOD_TICKS);
    __asm__ volatile("csrw satp, %0" :: "r"(satp) : "memory");
    __asm__ volatile("sfence.vma zero, zero" ::: "memory");
    __asm__ volatile("csrw mstatus, %0" :: "r"(mstatus) : "memory");
    __asm__ volatile("csrw mepc, %0" ::
                     "r"((uint32_t)(uintptr_t)supervisor_main) : "memory");
    __asm__ volatile("mret" ::: "memory");
    __builtin_unreachable();
}

static uint32_t block_read_sector(uint32_t lba,
                                  uint32_t words[BITLING_BLOCK_SECTOR_WORDS])
{
    BITLING_REG32(BITLING_BLOCK_COMMAND) = BITLING_BLOCK_COMMAND_IDLE;
    BITLING_REG32(BITLING_BLOCK_LBA) = lba;
    BITLING_REG32(BITLING_BLOCK_COMMAND) = BITLING_BLOCK_COMMAND_READ;

    uint32_t complete = 0;
    for (uint32_t attempts = 0; attempts < UINT32_C(1000000); ++attempts) {
        uint32_t status = reg32(BITLING_BLOCK_STATUS);
        if ((status & BITLING_BLOCK_STATUS_ERROR) != 0) {
            return 0;
        }
        if ((status & BITLING_BLOCK_STATUS_DONE) != 0) {
            complete = 1;
            break;
        }
    }
    if (complete == 0) {
        return 0;
    }

    for (uint32_t i = 0; i < BITLING_BLOCK_SECTOR_WORDS; ++i) {
        words[i] = reg32(BITLING_BLOCK_DATA);
    }
    uint32_t status = reg32(BITLING_BLOCK_STATUS);
    return (status & BITLING_BLOCK_STATUS_DONE) != 0 &&
           (status & BITLING_BLOCK_STATUS_ERROR) == 0;
}

static uint32_t block_write_sector(uint32_t lba,
                                   const uint32_t words[BITLING_BLOCK_SECTOR_WORDS])
{
    BITLING_REG32(BITLING_BLOCK_COMMAND) = BITLING_BLOCK_COMMAND_IDLE;
    BITLING_REG32(BITLING_BLOCK_LBA) = lba;
    for (uint32_t i = 0; i < BITLING_BLOCK_SECTOR_WORDS; ++i) {
        BITLING_REG32(BITLING_BLOCK_DATA) = words[i];
    }
    BITLING_REG32(BITLING_BLOCK_COMMAND) = BITLING_BLOCK_COMMAND_WRITE;
    for (uint32_t attempts = 0; attempts < UINT32_C(1000000); ++attempts) {
        uint32_t status = reg32(BITLING_BLOCK_STATUS);
        if ((status & BITLING_BLOCK_STATUS_ERROR) != 0) {
            return 0;
        }
        if ((status & BITLING_BLOCK_STATUS_DONE) != 0) {
            return 1;
        }
    }
    return 0;
}

static void uart_putc(uint32_t port, char c)
{
    uint32_t base = port == UART0_INDEX ? BITLING_UART0_BASE : BITLING_UART1_BASE;
    for (uint32_t attempts = 0; attempts < UINT32_C(100000); ++attempts) {
        if ((reg32(base + UINT32_C(0x08)) & BITLING_UART_STATUS_TX_READY) != 0) {
            BITLING_REG32(base + UINT32_C(0x04)) = (uint8_t)c;
            return;
        }
    }
}

static void serial_putc(char c)
{
    uart_putc(UART0_INDEX, c);
    uart_putc(UART1_INDEX, c);
}

static void serial_write(const char *text)
{
    while (*text != '\0') {
        serial_putc(*text++);
    }
}

static void serial_write_u32(uint32_t value)
{
    char digits[10];
    uint32_t count = 0;
    do {
        digits[count++] = (char)('0' + value % 10);
        value /= 10;
    } while (value != 0 && count < sizeof(digits));
    while (count != 0) {
        serial_putc(digits[--count]);
    }
}

static uint32_t parse_u32(const char *text, uint32_t *value)
{
    uint32_t result = 0;
    uint32_t any = 0;
    while (*text >= '0' && *text <= '9') {
        result = result * 10 + (uint32_t)(*text - '0');
        ++text;
        any = 1;
    }
    *value = result;
    return any;
}

static uint32_t text_equals(const char *a, const char *b)
{
    while (*a != '\0' && *b != '\0') {
        if (*a++ != *b++) {
            return 0;
        }
    }
    return *a == '\0' && *b == '\0';
}

static uint32_t text_starts_with(const char *text, const char *prefix)
{
    while (*prefix != '\0') {
        if (*text++ != *prefix++) {
            return 0;
        }
    }
    return 1;
}

static const uint8_t note_phrase[8] = {60, 64, 67, 72, 67, 64, 60, RF_REST_NOTE};

static void rf_send_note(uint8_t note)
{
    if ((reg32(BITLING_RF_STATUS) & BITLING_RF_STATUS_TX_READY) == 0) {
        return;
    }

    uint8_t packet[BITLING_RF_NOTE_PAYLOAD_BYTES];
    packet[BITLING_RF_NOTE_OFFSET_MAGIC] = BITLING_RF_NOTE_MAGIC;
    packet[BITLING_RF_NOTE_OFFSET_VERSION] = BITLING_RF_NOTE_VERSION;
    packet[BITLING_RF_NOTE_OFFSET_TYPE] = BITLING_RF_NOTE_TYPE;
    packet[BITLING_RF_NOTE_OFFSET_PITCH] = note;
    packet[BITLING_RF_NOTE_OFFSET_VELOCITY] = note == RF_REST_NOTE ? 0 : 96;
    packet[BITLING_RF_NOTE_OFFSET_DURATION_10MS] = 50;
    packet[BITLING_RF_NOTE_OFFSET_SEQUENCE] = (uint8_t)tx_sequence++;

    BITLING_REG32(BITLING_RF_TX_LENGTH) = BITLING_RF_NOTE_PAYLOAD_BYTES;
    for (uint32_t i = 0; i < BITLING_RF_NOTE_PAYLOAD_BYTES; ++i) {
        BITLING_REG32(BITLING_RF_TX_FIFO) = packet[i];
    }
    BITLING_REG32(BITLING_RF_TX_COMMIT) = BITLING_RF_TX_COMMIT_START;
    ++tx_packets;
}

static uint32_t rf_note = 60;

static void print_status(void)
{
    serial_write("BOOT ");
    serial_write_u32(boot_count);
    serial_write(" RF ");
    serial_write_u32(rf_frequency_hz);
    serial_write(" NOTE ");
    serial_write_u32(rf_note);
    serial_write(" TX ");
    serial_write_u32(tx_packets);
    serial_write(storage_ok ? " BLOCK OK\r\n" : " BLOCK ERR\r\n");
}

static void process_command(char *line)
{
    while (*line == ' ') {
        ++line;
    }

    if (text_equals(line, "HELP")) {
        serial_write("HELP STATUS RF [HZ|ON|OFF] NOTE <48..74> PLAY\r\n");
    } else if (text_equals(line, "STATUS")) {
        print_status();
    } else if (text_equals(line, "PLAY")) {
        manual_note_enabled = 0;
        rf_enabled = 1;
        serial_write("RF TUNE PLAYING\r\n");
    } else if (text_equals(line, "RF ON")) {
        rf_enabled = 1;
        serial_write("RF ON\r\n");
    } else if (text_equals(line, "RF OFF")) {
        rf_enabled = 0;
        serial_write("RF OFF\r\n");
    } else if (text_starts_with(line, "RF ")) {
        uint32_t frequency;
        if (parse_u32(line + 3, &frequency) &&
            frequency >= BITLING_RF_MIN_FREQUENCY_HZ &&
            frequency <= BITLING_RF_MAX_FREQUENCY_HZ) {
            rf_frequency_hz = frequency;
            BITLING_REG32(BITLING_RF_FREQUENCY_HZ) = frequency;
            serial_write("RF HZ ");
            serial_write_u32(frequency);
            serial_write("\r\n");
        } else {
            serial_write("RF RANGE 400000000..500000000\r\n");
        }
    } else if (text_starts_with(line, "NOTE ")) {
        uint32_t note;
        if (parse_u32(line + 5, &note) &&
            note >= 48 && note < 48 + 27) {
            rf_note = note;
            manual_note_enabled = 1;
            rf_enabled = 1;
            serial_write("NOTE ");
            serial_write_u32(note);
            serial_write("\r\n");
        } else {
            serial_write("NOTE RANGE 48..74\r\n");
        }
    } else if (*line != '\0') {
        serial_write("UNKNOWN COMMAND; TYPE HELP\r\n");
    }
}

static void poll_uart_port(uint32_t port)
{
    uint32_t base = port == UART0_INDEX ? BITLING_UART0_BASE : BITLING_UART1_BASE;
    while ((reg32(base + UINT32_C(0x08)) &
            BITLING_UART_STATUS_RX_AVAILABLE) != 0) {
        char c = (char)(reg32(base + UINT32_C(0x0c)) & UINT32_C(0xff));
        uint32_t length = command_lengths[port];
        if (c == '\r') {
            c = '\n';
        }
        if (c == '\b' || c == UINT8_C(0x7f)) {
            if (length != 0) {
                command_lengths[port] = length - 1;
                serial_write("\b \b");
            }
        } else if (c == '\n') {
            command_lines[port][length] = '\0';
            serial_putc('\r');
            serial_putc('\n');
            process_command(command_lines[port]);
            command_lengths[port] = 0;
            serial_write("> ");
        } else if (c >= 32 && length + 1 < LINE_CAPACITY) {
            if (c >= 'a' && c <= 'z') {
                c = (char)(c - 'a' + 'A');
            }
            command_lines[port][length] = c;
            command_lengths[port] = length + 1;
            serial_putc(c);
        }
    }
}

static void supervisor_main(void)
{
    BITLING_REG32(BITLING_UART0_BAUD) = UINT32_C(9600);
    BITLING_REG32(BITLING_UART1_BAUD) = UINT32_C(9600);

    uint32_t supervisor_stack_top =
        (uint32_t)(uintptr_t)(supervisor_trap_stack + sizeof(supervisor_trap_stack));
    __asm__ volatile("csrw sscratch, %0" :: "r"(supervisor_stack_top));
    __asm__ volatile("csrw stvec, %0" :: "r"((uint32_t)(uintptr_t)supervisor_trap));
    __asm__ volatile("csrs sie, %0" :: "r"(SIE_STIE));
    __asm__ volatile("csrs sstatus, %0" :: "r"(SSTATUS_SIE));

    storage_ok = block_read_sector(0, sector_words);
    if (storage_ok != 0) {
        boot_count = sector_words[0] + 1;
        sector_words[0] = boot_count;
        storage_ok = block_write_sector(0, sector_words);
    }

    BITLING_REG32(BITLING_RF_FREQUENCY_HZ) = rf_frequency_hz;
    BITLING_REG32(BITLING_RF_BANDWIDTH_HZ) = BITLING_RF_DEFAULT_BANDWIDTH_HZ;
    next_rf_tick = read_clint_time() + RF_PERIOD_TICKS;
    serial_write("\r\nBITLING SOC1 S-MODE HOME SHELL\r\n");
    serial_write("BOOT COUNTER ");
    serial_write_u32(boot_count);
    serial_write("\r\nTYPE HELP FOR COMMANDS\r\n> ");

    for (;;) {
        poll_uart_port(UART0_INDEX);
        poll_uart_port(UART1_INDEX);

        uint64_t now = read_clint_time();
        if (rf_enabled != 0 && now >= next_rf_tick) {
            next_rf_tick += RF_PERIOD_TICKS;
            uint8_t note;
            if (manual_note_enabled != 0) {
                note = (uint8_t)rf_note;
            } else {
                note = note_phrase[phrase_index];
                phrase_index = (phrase_index + 1) & UINT32_C(7);
                rf_note = note;
            }
            rf_send_note(note);
        }
        __asm__ volatile("wfi" ::: "memory");
    }
}

int main(void)
{
    setup_sv32_identity_map();
    enter_supervisor();
}
