#include <stdint.h>

#include "bitling_system.h"

#define TERMINAL_COLUMNS UINT32_C(50)
#define TERMINAL_ROWS UINT32_C(27)
#define GLYPH_WIDTH UINT32_C(5)
#define GLYPH_HEIGHT UINT32_C(7)
#define CELL_WIDTH UINT32_C(6)
#define CELL_HEIGHT UINT32_C(8)
#define KEY_COUNT UINT32_C(40)
#define ROW_DWELL_TICKS UINT32_C(48)
#define SERIAL_POLL_TICKS UINT32_C(96)
#define FRAME_TICKS UINT32_C(4800)
#define ROW_MASK UINT32_C(0x0000000f)
#define COLUMN_MASK UINT32_C(0x00003ff0)

static uint16_t framebuffer[BITLING_TERMINAL_TFT_WIDTH *
                            BITLING_TERMINAL_TFT_HEIGHT];
static char console[TERMINAL_ROWS][TERMINAL_COLUMNS];
static uint8_t key_debounce[KEY_COUNT];
static uint8_t key_stable[KEY_COUNT];
static uint32_t cursor_row;
static uint32_t cursor_column;
static uint32_t shell_text_started;
static uint32_t scan_row;
static uint32_t waiting_for_row_sample;
static uint32_t last_scan_tick;
static uint32_t last_frame_tick;
static uint32_t frame_dirty = 1;

/* Exact systems.py row-major keycap order: 1234567890, QWERTYUIOP,
   ASDFGHJKL/BS, ZXCVBNM/./SP/RET. */
static const char keymap[KEY_COUNT] = {
    '1','2','3','4','5','6','7','8','9','0',
    'Q','W','E','R','T','Y','U','I','O','P',
    'A','S','D','F','G','H','J','K','L','\b',
    'Z','X','C','V','B','N','M','.',' ','\n'
};

/* Five vertical columns per glyph, seven low bits high-to-low. */
static const uint8_t font[36][GLYPH_WIDTH] = {
    {0x7e,0x11,0x11,0x11,0x7e}, {0x7f,0x49,0x49,0x49,0x36},
    {0x3e,0x41,0x41,0x41,0x22}, {0x7f,0x41,0x41,0x22,0x1c},
    {0x7f,0x49,0x49,0x49,0x41}, {0x7f,0x09,0x09,0x09,0x01},
    {0x3e,0x41,0x49,0x49,0x7a}, {0x7f,0x08,0x08,0x08,0x7f},
    {0x00,0x41,0x7f,0x41,0x00}, {0x20,0x40,0x41,0x3f,0x01},
    {0x7f,0x08,0x14,0x22,0x41}, {0x7f,0x40,0x40,0x40,0x40},
    {0x7f,0x02,0x0c,0x02,0x7f}, {0x7f,0x04,0x08,0x10,0x7f},
    {0x3e,0x41,0x41,0x41,0x3e}, {0x7f,0x09,0x09,0x09,0x06},
    {0x3e,0x41,0x51,0x21,0x5e}, {0x7f,0x09,0x19,0x29,0x46},
    {0x46,0x49,0x49,0x49,0x31}, {0x01,0x01,0x7f,0x01,0x01},
    {0x3f,0x40,0x40,0x40,0x3f}, {0x1f,0x20,0x40,0x20,0x1f},
    {0x3f,0x40,0x38,0x40,0x3f}, {0x63,0x14,0x08,0x14,0x63},
    {0x07,0x08,0x70,0x08,0x07}, {0x61,0x51,0x49,0x45,0x43},
    {0x3e,0x51,0x49,0x45,0x3e}, {0x00,0x42,0x7f,0x40,0x00},
    {0x42,0x61,0x51,0x49,0x46}, {0x21,0x41,0x45,0x4b,0x31},
    {0x18,0x14,0x12,0x7f,0x10}, {0x27,0x45,0x45,0x45,0x39},
    {0x3c,0x4a,0x49,0x49,0x30}, {0x01,0x71,0x09,0x05,0x03},
    {0x36,0x49,0x49,0x49,0x36}, {0x06,0x49,0x49,0x29,0x1e}
};

static uint32_t reg32(uint32_t address)
{
    return BITLING_REG32(address);
}

static void set_pixel(uint32_t x, uint32_t y, uint16_t color)
{
    if (x < BITLING_TERMINAL_TFT_WIDTH && y < BITLING_TERMINAL_TFT_HEIGHT) {
        framebuffer[y * BITLING_TERMINAL_TFT_WIDTH + x] = color;
    }
}

static void fill(uint16_t color)
{
    for (uint32_t i = 0; i < BITLING_TERMINAL_TFT_WIDTH *
                              BITLING_TERMINAL_TFT_HEIGHT; ++i) {
        framebuffer[i] = color;
    }
}

static void fill_rect(uint32_t x, uint32_t y, uint32_t width,
                      uint32_t height, uint16_t color)
{
    for (uint32_t row = 0; row < height; ++row) {
        for (uint32_t column = 0; column < width; ++column) {
            set_pixel(x + column, y + row, color);
        }
    }
}

static uint32_t glyph_index(char c)
{
    if (c >= 'A' && c <= 'Z') {
        return (uint32_t)(c - 'A');
    }
    if (c >= '0' && c <= '9') {
        return UINT32_C(26) + (uint32_t)(c - '0');
    }
    return UINT32_MAX;
}

static uint8_t glyph_column(char c, uint32_t column)
{
    uint32_t index = glyph_index(c);
    if (index != UINT32_MAX) {
        return font[index][column];
    }
    switch (c) {
    case '.': return column == 2 ? UINT8_C(0x60) : 0;
    case ':': return column == 2 ? UINT8_C(0x36) : 0;
    case '-': return column == 0 || column == 4 ? 0 : UINT8_C(0x08);
    case '/':
        return column == 0 ? UINT8_C(0x20) :
               column == 1 ? UINT8_C(0x10) :
               column == 2 ? UINT8_C(0x08) :
               column == 3 ? UINT8_C(0x04) : UINT8_C(0x02);
    case '>':
        return column == 0 ? UINT8_C(0x41) :
               column == 1 ? UINT8_C(0x22) :
               column == 2 ? UINT8_C(0x14) :
               column == 3 ? UINT8_C(0x08) : 0;
    case '<':
        return column == 4 ? UINT8_C(0x41) :
               column == 3 ? UINT8_C(0x22) :
               column == 2 ? UINT8_C(0x14) :
               column == 1 ? UINT8_C(0x08) : 0;
    case '?':
        return column == 0 ? UINT8_C(0x02) :
               column == 1 ? UINT8_C(0x01) :
               column == 2 ? UINT8_C(0x51) :
               column == 3 ? UINT8_C(0x09) : UINT8_C(0x06);
    default: return 0;
    }
}

static void draw_char(uint32_t x, uint32_t y, char c, uint16_t foreground,
                      uint16_t background)
{
    fill_rect(x, y, CELL_WIDTH, CELL_HEIGHT, background);
    for (uint32_t column = 0; column < GLYPH_WIDTH; ++column) {
        uint8_t bits = glyph_column(c, column);
        for (uint32_t row = 0; row < GLYPH_HEIGHT; ++row) {
            if ((bits & (UINT8_C(1) << row)) != 0) {
                set_pixel(x + column, y + row, foreground);
            }
        }
    }
}

static void draw_text(uint32_t x, uint32_t y, const char *text,
                      uint16_t foreground, uint16_t background)
{
    while (*text != '\0' && x + CELL_WIDTH <= BITLING_TERMINAL_TFT_WIDTH) {
        char c = *text++;
        if (c >= 'a' && c <= 'z') {
            c = (char)(c - 'a' + 'A');
        }
        draw_char(x, y, c, foreground, background);
        x += CELL_WIDTH;
    }
}

static void send_frame(void)
{
    BITLING_REG32(BITLING_SPI0_CS) = BITLING_SPI_CS_ACTIVE;
    for (uint32_t i = 0; i < BITLING_TERMINAL_TFT_WIDTH *
                              BITLING_TERMINAL_TFT_HEIGHT; ++i) {
        uint16_t pixel = framebuffer[i];
        while ((reg32(BITLING_SPI0_STATUS) & BITLING_SPI_STATUS_READY) == 0) {
        }
        BITLING_REG32(BITLING_SPI0_TX) = (uint8_t)(pixel >> 8);
        while ((reg32(BITLING_SPI0_STATUS) & BITLING_SPI_STATUS_READY) == 0) {
        }
        BITLING_REG32(BITLING_SPI0_TX) = (uint8_t)pixel;
    }
    BITLING_REG32(BITLING_SPI0_CS) = BITLING_SPI_CS_INACTIVE;
}

static void console_scroll(void)
{
    for (uint32_t row = 1; row < TERMINAL_ROWS; ++row) {
        for (uint32_t column = 0; column < TERMINAL_COLUMNS; ++column) {
            console[row - 1][column] = console[row][column];
        }
    }
    for (uint32_t column = 0; column < TERMINAL_COLUMNS; ++column) {
        console[TERMINAL_ROWS - 1][column] = ' ';
    }
    cursor_row = TERMINAL_ROWS - 1;
}

static void console_putc(char c)
{
    if (c == '\r') {
        return;
    }
    if (c == '\b' || c == UINT8_C(0x7f)) {
        if (cursor_column != 0) {
            console[cursor_row][--cursor_column] = ' ';
            frame_dirty = 1;
        }
        return;
    }
    if (c == '\n') {
        cursor_column = 0;
        if (++cursor_row == TERMINAL_ROWS) {
            console_scroll();
        }
        frame_dirty = 1;
        return;
    }
    if (c >= 32 && c <= 126) {
        if (c >= 'a' && c <= 'z') {
            c = (char)(c - 'a' + 'A');
        }
        console[cursor_row][cursor_column++] = c;
        if (cursor_column == TERMINAL_COLUMNS) {
            cursor_column = 0;
            if (++cursor_row == TERMINAL_ROWS) {
                console_scroll();
            }
        }
        frame_dirty = 1;
    }
}

static void draw_frame(void)
{
    const uint16_t background = UINT16_C(0x0863);
    const uint16_t foreground = UINT16_C(0x7fe0);
    fill(background);
    fill_rect(0, 0, BITLING_TERMINAL_TFT_WIDTH, 16, UINT16_C(0x18e3));
    draw_text(4, 4, "BITLING SERIAL TERMINAL", UINT16_C(0xffff), UINT16_C(0x18e3));
    for (uint32_t row = 0; row < TERMINAL_ROWS; ++row) {
        for (uint32_t column = 0; column < TERMINAL_COLUMNS; ++column) {
            draw_char(column * CELL_WIDTH, 20 + row * CELL_HEIGHT,
                      console[row][column], foreground, background);
        }
    }
    send_frame();
    frame_dirty = 0;
}

static void uart_send(uint8_t byte)
{
    while ((reg32(BITLING_UART0_STATUS) & BITLING_UART_STATUS_TX_READY) == 0) {
    }
    BITLING_REG32(BITLING_UART0_TX) = byte;
}

static void scan_one_row(uint32_t row)
{
    uint32_t output = reg32(BITLING_GPIO_OUTPUT);
    output |= ROW_MASK;
    output &= ~(UINT32_C(1) << row);
    BITLING_REG32(BITLING_GPIO_OUTPUT) = output;
}

static void handle_row_sample(uint32_t row)
{
    uint32_t inputs = reg32(BITLING_GPIO_INPUT);
    for (uint32_t column = 0; column < BITLING_KEYBOARD_COLUMNS; ++column) {
        uint32_t key = row * BITLING_KEYBOARD_COLUMNS + column;
        uint32_t mask = UINT32_C(1) <<
            (BITLING_KEYBOARD_COLUMN_GPIO_BASE + column);
        uint32_t down = (inputs & mask) == 0;

        if (down != 0) {
            if (key_debounce[key] < 2) {
                ++key_debounce[key];
            }
            if (key_debounce[key] == 2 && key_stable[key] == 0) {
                key_stable[key] = 1;
                uart_send((uint8_t)keymap[key]);
            }
        } else {
            if (key_debounce[key] != 0) {
                --key_debounce[key];
            }
            if (key_debounce[key] == 0) {
                key_stable[key] = 0;
            }
        }
    }
}

static void scan_keyboard(uint32_t now)
{
    if (now - last_scan_tick < ROW_DWELL_TICKS) {
        return;
    }
    last_scan_tick = now;

    if (waiting_for_row_sample == 0) {
        scan_one_row(scan_row);
        waiting_for_row_sample = 1;
    } else {
        handle_row_sample(scan_row);
        BITLING_REG32(BITLING_GPIO_OUTPUT) |= ROW_MASK;
        scan_row = (scan_row + 1) & UINT32_C(3);
        waiting_for_row_sample = 0;
    }
}

static void receive_uart(void)
{
    while ((reg32(BITLING_UART0_STATUS) &
            BITLING_UART_STATUS_RX_AVAILABLE) != 0) {
        char c = (char)(reg32(BITLING_UART0_RX) & UINT32_C(0xff));
        if (shell_text_started == 0) {
            for (uint32_t column = 0; column < TERMINAL_COLUMNS; ++column) {
                console[0][column] = ' ';
            }
            cursor_row = 0;
            cursor_column = 0;
            frame_dirty = 1;
            if (c == '\r' || c == '\n') {
                continue;
            }
            shell_text_started = 1;
        }
        console_putc(c);
    }
}

int main(void)
{
    BITLING_REG32(BITLING_UART0_BAUD) = UINT32_C(9600);
    BITLING_REG32(BITLING_GPIO_DIRECTION) |= ROW_MASK;
    BITLING_REG32(BITLING_GPIO_DIRECTION) &= ~COLUMN_MASK;
    BITLING_REG32(BITLING_GPIO_OUTPUT) |= ROW_MASK;
    for (uint32_t row = 0; row < TERMINAL_ROWS; ++row) {
        for (uint32_t column = 0; column < TERMINAL_COLUMNS; ++column) {
            console[row][column] = ' ';
        }
    }
    const char *boot_text = "WAITING FOR SOC1 SHELL";
    for (uint32_t i = 0; boot_text[i] != '\0'; ++i) {
        console[0][i] = boot_text[i];
    }
    draw_frame();
    last_frame_tick = BITLING_REG32(BITLING_SYS_ELAPSED_TICKS);
    uint32_t last_serial_poll = last_frame_tick;

    for (;;) {
        uint32_t now = BITLING_REG32(BITLING_SYS_ELAPSED_TICKS);
        scan_keyboard(now);
        if (now - last_serial_poll >= SERIAL_POLL_TICKS) {
            receive_uart();
            last_serial_poll = now;
        }
        if (frame_dirty != 0 && now - last_frame_tick >= FRAME_TICKS) {
            draw_frame();
            last_frame_tick = now;
        }
    }
}
