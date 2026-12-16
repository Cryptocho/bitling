#include <stdint.h>

#include "bitling_system.h"

#define SAMPLE_COUNT UINT32_C(64)
#define FRAME_TICKS UINT32_C(4800)
#define INPUT_POLL_TICKS UINT32_C(96)
#define NOTE_BASE_MIDI UINT32_C(48)
#define MAX_PACKET_BYTES UINT32_C(32)
#define RF_TUNE_STEP_HZ UINT32_C(24420)

static uint16_t framebuffer[BITLING_RADIO_TFT_WIDTH * BITLING_RADIO_TFT_HEIGHT];
static const uint16_t sine_table[SAMPLE_COUNT] = {
    2048, 2185, 2321, 2454, 2584, 2708, 2826, 2936,
    3038, 3130, 3212, 3283, 3341, 3388, 3421, 3441,
    3448, 3441, 3421, 3388, 3341, 3283, 3212, 3130,
    3038, 2936, 2826, 2708, 2584, 2454, 2321, 2185,
    2048, 1911, 1775, 1642, 1512, 1388, 1270, 1160,
    1058, 966, 884, 813, 755, 708, 675, 655,
    648, 655, 675, 708, 755, 813, 884, 966,
    1058, 1160, 1270, 1388, 1512, 1642, 1775, 1911
};

/* C3 through D5, one phase increment per note at 96 kHz. */
static const uint32_t note_steps[27] = {
     5852466,  6200470,  6569170,  6959793,  7373645,  7812103,
     8276635,  8768789,  9290207,  9842633, 10427908, 11047985,
    11704931, 12400940, 13138341, 13919586, 14747289, 15624205,
    16553269, 17537577, 18580418, 19685267, 20855815, 22095965,
    23409858, 24801884, 26276677
};

static const uint8_t font[36][5] = {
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

static uint32_t frequency_hz = BITLING_RF_DEFAULT_FREQUENCY_HZ;
static uint32_t last_tune_adc = UINT32_MAX;
static uint32_t volume_level = UINT32_C(2048);
static uint32_t last_note = UINT32_MAX;
static uint32_t last_velocity;
static uint32_t note_duration_ticks;
static uint32_t note_started_tick;
static uint32_t phase;
static uint32_t audio_tick;
static uint32_t audio_clock_started;
static uint32_t valid_packets;
static uint32_t invalid_packets;
static uint32_t sequence_number;
static uint32_t frame_dirty = 1;
static int32_t last_rssi;

static uint32_t reg32(uint32_t address)
{
    return BITLING_REG32(address);
}

static void send_frame(void);

static uint32_t read_adc(uint32_t previous)
{
    while (reg32(BITLING_ADC_FIFO_COUNT) != 0) {
        previous = reg32(BITLING_ADC_FIFO_POP) & UINT32_C(0x0fff);
    }
    return previous;
}

static void update_tune(void)
{
    uint32_t raw = read_adc(last_tune_adc == UINT32_MAX ? UINT32_C(1351)
                                                        : last_tune_adc);
    if (raw != last_tune_adc) {
        last_tune_adc = raw;
        frequency_hz = BITLING_RF_MIN_FREQUENCY_HZ + raw * RF_TUNE_STEP_HZ;
        BITLING_REG32(BITLING_RF_FREQUENCY_HZ) = frequency_hz;
        BITLING_REG32(BITLING_RF_BANDWIDTH_HZ) = BITLING_RF_DEFAULT_BANDWIDTH_HZ;
        frame_dirty = 1;
    }
}

static void update_volume(void)
{
    while (reg32(BITLING_ADC1_FIFO_COUNT) != 0) {
        volume_level =
            reg32(BITLING_ADC1_FIFO_POP) & UINT32_C(0x0fff);
    }
}

static void accept_packet(void)
{
    uint32_t status = reg32(BITLING_RF_STATUS);
    while ((status & BITLING_RF_STATUS_RX_AVAILABLE) != 0) {
        uint32_t length = reg32(BITLING_RF_RX_LENGTH);
        int32_t packet_rssi = (int32_t)reg32(BITLING_RF_RSSI);
        uint8_t packet[MAX_PACKET_BYTES];
        uint32_t kept = length < MAX_PACKET_BYTES ? length : MAX_PACKET_BYTES;
        for (uint32_t i = 0; i < length; ++i) {
            uint8_t value = (uint8_t)reg32(BITLING_RF_RX_FIFO);
            if (i < kept) {
                packet[i] = value;
            }
        }

        if ((status & BITLING_RF_STATUS_RX_VALID) != 0 &&
            length == BITLING_RF_NOTE_PAYLOAD_BYTES &&
            packet[BITLING_RF_NOTE_OFFSET_MAGIC] == BITLING_RF_NOTE_MAGIC &&
            packet[BITLING_RF_NOTE_OFFSET_VERSION] == BITLING_RF_NOTE_VERSION &&
            packet[BITLING_RF_NOTE_OFFSET_TYPE] == BITLING_RF_NOTE_TYPE) {
            uint32_t note = packet[BITLING_RF_NOTE_OFFSET_PITCH];
            uint32_t velocity = packet[BITLING_RF_NOTE_OFFSET_VELOCITY];
            uint32_t duration = packet[BITLING_RF_NOTE_OFFSET_DURATION_10MS];
            if (note == UINT8_C(0xff) || velocity == 0) {
                last_note = UINT32_MAX;
                last_velocity = 0;
                note_duration_ticks = 0;
            } else if (note >= NOTE_BASE_MIDI && note < NOTE_BASE_MIDI + 27) {
                last_note = note;
                last_velocity = velocity;
                note_duration_ticks = duration * UINT32_C(960);
            note_started_tick = BITLING_REG32(BITLING_SYS_ELAPSED_TICKS);
                phase = 0;
            } else {
                last_note = UINT32_MAX;
                note_duration_ticks = 0;
            }
            sequence_number = packet[BITLING_RF_NOTE_OFFSET_SEQUENCE];
            last_rssi = packet_rssi;
            ++valid_packets;
        } else {
            last_rssi = packet_rssi;
            ++invalid_packets;
        }
        frame_dirty = 1;
        status = reg32(BITLING_RF_STATUS);
    }
}

static void set_pixel(uint32_t x, uint32_t y, uint16_t color)
{
    if (x < BITLING_RADIO_TFT_WIDTH && y < BITLING_RADIO_TFT_HEIGHT) {
        framebuffer[y * BITLING_RADIO_TFT_WIDTH + x] = color;
    }
}

static void fill(uint16_t color)
{
    for (uint32_t i = 0; i < BITLING_RADIO_TFT_WIDTH *
                              BITLING_RADIO_TFT_HEIGHT; ++i) {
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

static uint8_t glyph_column(char c, uint32_t column)
{
    uint32_t index;
    if (c >= 'A' && c <= 'Z') {
        index = (uint32_t)(c - 'A');
    } else if (c >= '0' && c <= '9') {
        index = UINT32_C(26) + (uint32_t)(c - '0');
    } else if (c == '.') {
        return column == 2 ? UINT8_C(0x60) : 0;
    } else if (c == ':') {
        return column == 2 ? UINT8_C(0x36) : 0;
    } else if (c == '-') {
        return column == 0 || column == 4 ? 0 : UINT8_C(0x08);
    } else {
        return 0;
    }
    return font[index][column];
}

static void draw_char(uint32_t x, uint32_t y, char c, uint16_t foreground,
                      uint16_t background)
{
    fill_rect(x, y, 6, 8, background);
    for (uint32_t column = 0; column < 5; ++column) {
        uint8_t bits = glyph_column(c, column);
        for (uint32_t row = 0; row < 7; ++row) {
            if ((bits & (UINT8_C(1) << row)) != 0) {
                set_pixel(x + column, y + row, foreground);
            }
        }
    }
}

static uint32_t draw_text(uint32_t x, uint32_t y, const char *text,
                          uint16_t foreground, uint16_t background)
{
    uint32_t start = x;
    while (*text != '\0' && x + 6 <= BITLING_RADIO_TFT_WIDTH) {
        char c = *text++;
        if (c >= 'a' && c <= 'z') {
            c = (char)(c - 'a' + 'A');
        }
        draw_char(x, y, c, foreground, background);
        x += 6;
    }
    return x - start;
}

static uint32_t format_u32(uint32_t value, char *buffer)
{
    char reverse[10];
    uint32_t count = 0;
    do {
        reverse[count++] = (char)('0' + value % 10);
        value /= 10;
    } while (value != 0 && count < sizeof(reverse));
    for (uint32_t i = 0; i < count; ++i) {
        buffer[i] = reverse[count - i - 1];
    }
    buffer[count] = '\0';
    return count;
}

static void format_i32(int32_t value, char *buffer)
{
    if (value < 0) {
        buffer[0] = '-';
        format_u32(UINT32_C(0) - (uint32_t)value, buffer + 1);
    } else {
        format_u32((uint32_t)value, buffer);
    }
}

static void draw_frame(void)
{
    const uint16_t background = UINT16_C(0x0841);
    const uint16_t cyan = UINT16_C(0x07ff);
    const uint16_t white = UINT16_C(0xffff);
    const uint16_t green = UINT16_C(0x07e0);
    fill(background);
    fill_rect(0, 0, BITLING_RADIO_TFT_WIDTH, 16, UINT16_C(0x18c3));
    draw_text(4, 4, "BITLING RADIO", white, UINT16_C(0x18c3));

    char number[12];
    draw_text(8, 28, "TUNE HZ", cyan, background);
    format_u32(frequency_hz, number);
    draw_text(8, 40, number, white, background);
    draw_text(8, 58, "BW 100 KHZ", cyan, background);
    draw_text(8, 76, "RX VALID", cyan, background);
    format_u32(valid_packets, number);
    draw_text(8, 88, number, white, background);
    draw_text(8, 104, "NOTE", cyan, background);
    if (last_note == UINT32_MAX) {
        draw_text(40, 104, "SILENT", white, background);
    } else {
        format_u32(last_note, number);
        draw_text(40, 104, number, white, background);
        fill_rect(8, 118, last_velocity * 120 / 127, 4, green);
    }
    draw_text(88, 28, "RSSI", cyan, background);
    format_i32(last_rssi, number);
    draw_text(88, 40, number, white, background);
    draw_text(88, 58, "SEQ", cyan, background);
    format_u32(sequence_number, number);
    draw_text(88, 70, number, white, background);
    draw_text(88, 88, "CRC ERR", cyan, background);
    format_u32(invalid_packets, number);
    draw_text(88, 100, number, white, background);
    send_frame();
    frame_dirty = 0;
}

static void send_frame(void)
{
    BITLING_REG32(BITLING_SPI0_CS) = BITLING_SPI_CS_ACTIVE;
    for (uint32_t i = 0; i < BITLING_RADIO_TFT_WIDTH *
                              BITLING_RADIO_TFT_HEIGHT; ++i) {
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

static uint32_t audio_sample(void)
{
    uint32_t now = BITLING_REG32(BITLING_SYS_ELAPSED_TICKS);
    if (last_note == UINT32_MAX || note_duration_ticks == 0 ||
        now - note_started_tick >= note_duration_ticks) {
        last_note = UINT32_MAX;
        last_velocity = 0;
        return UINT32_C(2048);
    }

    uint32_t index = last_note - NOTE_BASE_MIDI;
    phase += note_steps[index];
    int32_t wave = (int32_t)sine_table[phase >> 26] - INT32_C(2048);
    int32_t velocity_scaled =
        (wave * (int32_t)last_velocity) / INT32_C(127);
    int32_t scaled =
        (velocity_scaled * (int32_t)volume_level) / INT32_C(4095);
    return (uint32_t)(INT32_C(2048) + scaled);
}

static void generate_audio(void)
{
    uint32_t now = BITLING_REG32(BITLING_SYS_ELAPSED_TICKS);
    if (audio_clock_started == 0) {
        audio_tick = now;
        audio_clock_started = 1;
    }

    uint32_t slots = reg32(BITLING_DAC_FIFO_FREE);
    while (slots != 0) {
        now = BITLING_REG32(BITLING_SYS_ELAPSED_TICKS);
        if (now == audio_tick) {
            break;
        }
        BITLING_REG32(BITLING_DAC_FIFO_PUSH) = audio_sample();
        ++audio_tick;
        --slots;
    }
}

int main(void)
{
    BITLING_REG32(BITLING_RF_BANDWIDTH_HZ) = BITLING_RF_DEFAULT_BANDWIDTH_HZ;
    frequency_hz = BITLING_RF_MIN_FREQUENCY_HZ +
                   UINT32_C(1351) * RF_TUNE_STEP_HZ;
    BITLING_REG32(BITLING_RF_FREQUENCY_HZ) = frequency_hz;
    uint32_t last_frame_tick = BITLING_REG32(BITLING_SYS_ELAPSED_TICKS);
    uint32_t last_input_poll = last_frame_tick;
    draw_frame();

    for (;;) {
        uint32_t now = BITLING_REG32(BITLING_SYS_ELAPSED_TICKS);
        if (now - last_input_poll >= INPUT_POLL_TICKS) {
            update_tune();
            accept_packet();
            last_input_poll = now;
        }
        update_volume();
        generate_audio();

        now = BITLING_REG32(BITLING_SYS_ELAPSED_TICKS);
        if (frame_dirty != 0 || now - last_frame_tick >= FRAME_TICKS) {
            draw_frame();
            last_frame_tick = now;
        }
    }
}
