#include <stdint.h>

#include "bitling_mmio.h"

#define OLED_WIDTH UINT32_C(128)
#define OLED_HEIGHT UINT32_C(64)
#define OLED_FRAME_BYTES UINT32_C(1024)
#define BUTTON_MASK (BITLING_GPIO1_BIT | BITLING_GPIO2_BIT | BITLING_GPIO3_BIT)
#define PIEZO_BIT BITLING_GPIO4_BIT
#define FRAME_TICKS UINT32_C(4800)
#define DEBOUNCE_TICKS UINT32_C(960)
#define CHIRP_STAGE_TICKS UINT32_C(4800)
#define MOOD_TICKS UINT32_C(144000)
#define HOUR_SECONDS UINT32_C(3600)

#define MOOD_NONE UINT32_C(0)
#define MOOD_FEED UINT32_C(1)
#define MOOD_PLAY UINT32_C(2)

static uint8_t framebuffer[OLED_FRAME_BYTES];
static uint32_t last_feed_epoch;
static uint32_t frame_number;
static uint32_t last_frame_tick;
static uint32_t mood;
static uint32_t mood_started;
static uint32_t resting;
static uint32_t candidate_buttons;
static uint32_t stable_buttons;
static uint32_t candidate_since;
static uint32_t buttons_initialized;
static uint32_t boot_tick;
static uint32_t show_away_sleep;
static uint32_t chirp_active;
static uint32_t chirp_kind;
static uint32_t chirp_stage;
static uint32_t chirp_started;
static uint32_t chirp_next_toggle;
static uint32_t chirp_half_period;
static uint32_t piezo_high;

static const uint8_t body_widths[21] = {
    12, 18, 22, 26, 30, 32, 34, 36, 36, 36, 36,
    36, 36, 36, 34, 32, 30, 26, 22, 16, 10
};

static const uint8_t chirp_half_periods[3][2] = {
    {55, 41}, {73, 55}, {109, 109}
};

static void set_pixel(uint32_t x, uint32_t y)
{
    if (x < OLED_WIDTH && y < OLED_HEIGHT) {
        uint32_t index = ((y >> 3) << 7) + x;
        framebuffer[index] |= (uint8_t)(UINT32_C(1) << (y & 7));
    }
}

static void clear_pixel(uint32_t x, uint32_t y)
{
    if (x < OLED_WIDTH && y < OLED_HEIGHT) {
        uint32_t index = ((y >> 3) << 7) + x;
        framebuffer[index] &= (uint8_t)~(UINT32_C(1) << (y & 7));
    }
}

static void hline(uint32_t x, uint32_t y, uint32_t length)
{
    for (uint32_t i = 0; i < length; ++i) {
        set_pixel(x + i, y);
    }
}

static void clear_hline(uint32_t x, uint32_t y, uint32_t length)
{
    for (uint32_t i = 0; i < length; ++i) {
        clear_pixel(x + i, y);
    }
}

static void clear_frame(void)
{
    for (uint32_t i = 0; i < OLED_FRAME_BYTES; ++i) {
        framebuffer[i] = 0;
    }
}

static void draw_triangle_ear(uint32_t left, uint32_t top)
{
    for (uint32_t row = 0; row < 7; ++row) {
        uint32_t inset = (6 - row) >> 1;
        hline(left + inset, top + row, 8 - inset * 2);
    }
}

static void draw_wings(uint32_t y, uint32_t flap)
{
    for (uint32_t row = 0; row < 9; ++row) {
        uint32_t length = flap != 0 ? 10 - row : row + 2;
        hline(39 + row, y + row, length);
        hline(89 - row - length, y + row, length);
    }
}

static void draw_creature(uint32_t now, uint32_t hunger)
{
    uint32_t bob = frame_number & UINT32_C(1);
    uint32_t body_top = UINT32_C(23) + bob;
    draw_wings(body_top + 8, (frame_number >> 2) & UINT32_C(1));

    for (uint32_t row = 0; row < 21; ++row) {
        uint32_t width = body_widths[row];
        hline(UINT32_C(64) - width / 2, body_top + row, width);
    }

    draw_triangle_ear(UINT32_C(49), body_top - 6);
    draw_triangle_ear(UINT32_C(71), body_top - 6);

    /* A curled tail and tiny feet give the sprite a distinct silhouette. */
    hline(UINT32_C(82), body_top + 15, UINT32_C(5));
    set_pixel(UINT32_C(88), body_top + 14);
    set_pixel(UINT32_C(89), body_top + 13);
    set_pixel(UINT32_C(88), body_top + 12);
    hline(UINT32_C(53), body_top + 21, UINT32_C(7));
    hline(UINT32_C(68), body_top + 21, UINT32_C(7));

    uint32_t asleep = resting != 0 ||
        (show_away_sleep != 0 && now - boot_tick < UINT32_C(192000));
    uint32_t blink = (frame_number & UINT32_C(0x1f)) == 0;
    if (asleep != 0 || blink != 0) {
        clear_hline(UINT32_C(56), body_top + 9, UINT32_C(5));
        clear_hline(UINT32_C(67), body_top + 9, UINT32_C(5));
    } else {
        clear_hline(UINT32_C(57), body_top + 9, UINT32_C(3));
        clear_hline(UINT32_C(68), body_top + 9, UINT32_C(3));
        clear_hline(UINT32_C(57), body_top + 10, UINT32_C(3));
        clear_hline(UINT32_C(68), body_top + 10, UINT32_C(3));
    }
    clear_pixel(UINT32_C(64), body_top + 13);
    clear_pixel(UINT32_C(63), body_top + 14);
    clear_pixel(UINT32_C(65), body_top + 14);
    clear_pixel(UINT32_C(64), body_top + 15);

    /* Four pips show hunger; a pip fills for each elapsed-care stage. */
    for (uint32_t i = 0; i < 4; ++i) {
        uint32_t x = UINT32_C(12) + i * 7;
        hline(x, UINT32_C(8), UINT32_C(4));
        set_pixel(x, UINT32_C(9));
        set_pixel(x + 3, UINT32_C(9));
        hline(x, UINT32_C(10), UINT32_C(4));
        if (hunger <= i) {
            clear_pixel(x + 1, UINT32_C(9));
            clear_pixel(x + 2, UINT32_C(9));
        }
    }

    if (mood == MOOD_FEED && now - mood_started < MOOD_TICKS) {
        set_pixel(UINT32_C(61), UINT32_C(13));
        set_pixel(UINT32_C(63), UINT32_C(12));
        set_pixel(UINT32_C(65), UINT32_C(13));
        set_pixel(UINT32_C(63), UINT32_C(14));
    } else if (mood == MOOD_PLAY && now - mood_started < MOOD_TICKS) {
        set_pixel(UINT32_C(38), UINT32_C(19));
        set_pixel(UINT32_C(39), UINT32_C(18));
        set_pixel(UINT32_C(40), UINT32_C(19));
        set_pixel(UINT32_C(39), UINT32_C(20));
        set_pixel(UINT32_C(88), UINT32_C(19));
        set_pixel(UINT32_C(89), UINT32_C(18));
        set_pixel(UINT32_C(90), UINT32_C(19));
        set_pixel(UINT32_C(89), UINT32_C(20));
    } else if (asleep != 0) {
        /* A small Z marks sleep or a recent offline interval. */
        hline(UINT32_C(103), UINT32_C(10), UINT32_C(5));
        set_pixel(UINT32_C(107), UINT32_C(11));
        set_pixel(UINT32_C(106), UINT32_C(12));
        set_pixel(UINT32_C(105), UINT32_C(13));
        hline(UINT32_C(103), UINT32_C(14), UINT32_C(5));
    }
}

static void send_frame(void)
{
    BITLING_REG32(BITLING_SPI0_CS) = BITLING_SPI_CS_ACTIVE;
    for (uint32_t i = 0; i < OLED_FRAME_BYTES; ++i) {
        while ((BITLING_REG32(BITLING_SPI0_STATUS) &
                BITLING_SPI_STATUS_READY) == 0) {
        }
        BITLING_REG32(BITLING_SPI0_TX) = framebuffer[i];
    }
    BITLING_REG32(BITLING_SPI0_CS) = BITLING_SPI_CS_INACTIVE;
}

static void read_seconds(uint32_t low_address, uint32_t high_address,
                         uint32_t *low, uint32_t *high)
{
    uint32_t high_before;
    uint32_t high_after;
    do {
        high_before = BITLING_REG32(high_address);
        *low = BITLING_REG32(low_address);
        high_after = BITLING_REG32(high_address);
    } while (high_before != high_after);
    *high = high_after;
}

static uint32_t current_unix_seconds(void)
{
    uint32_t low;
    uint32_t high;
    read_seconds(BITLING_EXT_BUS_CHRONO_UNIX_SECONDS_LOW,
                 BITLING_EXT_BUS_CHRONO_UNIX_SECONDS_HIGH, &low, &high);
    (void)high;
    return low;
}

static void set_piezo(uint32_t high)
{
    uint32_t output = BITLING_REG32(BITLING_GPIO_OUTPUT);
    if (high != 0) {
        output |= PIEZO_BIT;
    } else {
        output &= ~PIEZO_BIT;
    }
    BITLING_REG32(BITLING_GPIO_OUTPUT) = output;
    piezo_high = high;
}

static void start_chirp(uint32_t kind, uint32_t now)
{
    chirp_active = 1;
    chirp_kind = kind;
    chirp_stage = 0;
    chirp_started = now;
    chirp_next_toggle = now;
    chirp_half_period = chirp_half_periods[kind][0];
    set_piezo(0);
}

static void service_chirp(uint32_t now)
{
    if (chirp_active == 0) {
        return;
    }

    if (now - chirp_started >= CHIRP_STAGE_TICKS) {
        if (chirp_stage == 0) {
            chirp_stage = 1;
            chirp_started += CHIRP_STAGE_TICKS;
            chirp_next_toggle = now;
            chirp_half_period = chirp_half_periods[chirp_kind][1];
            set_piezo(0);
        } else {
            chirp_active = 0;
            set_piezo(0);
            return;
        }
    }

    while (now - chirp_next_toggle >= chirp_half_period) {
        chirp_next_toggle += chirp_half_period;
        piezo_high ^= UINT32_C(1);
        uint32_t output = BITLING_REG32(BITLING_GPIO_OUTPUT);
        if (piezo_high != 0) {
            output |= PIEZO_BIT;
        } else {
            output &= ~PIEZO_BIT;
        }
        BITLING_REG32(BITLING_GPIO_OUTPUT) = output;
    }
}

static void press_buttons(uint32_t pressed, uint32_t now)
{
    if ((pressed & BITLING_GPIO1_BIT) != 0) {
        last_feed_epoch = current_unix_seconds();
        BITLING_REG32(BITLING_SYS_PERSISTENT_WORD) = last_feed_epoch;
        mood = MOOD_FEED;
        mood_started = now;
        resting = 0;
        start_chirp(0, now);
    } else if ((pressed & BITLING_GPIO2_BIT) != 0) {
        mood = MOOD_PLAY;
        mood_started = now;
        resting = 0;
        start_chirp(1, now);
    } else if ((pressed & BITLING_GPIO3_BIT) != 0) {
        mood = MOOD_NONE;
        resting = 1;
        start_chirp(2, now);
    }
}

static void scan_buttons(uint32_t now)
{
    uint32_t raw = (~BITLING_REG32(BITLING_GPIO_INPUT)) & BUTTON_MASK;
    if (buttons_initialized == 0) {
        candidate_buttons = raw;
        stable_buttons = raw;
        candidate_since = now;
        buttons_initialized = 1;
        return;
    }

    if (raw != candidate_buttons) {
        candidate_buttons = raw;
        candidate_since = now;
        return;
    }

    if (candidate_buttons != stable_buttons &&
        now - candidate_since >= DEBOUNCE_TICKS) {
        uint32_t pressed = candidate_buttons & ~stable_buttons;
        stable_buttons = candidate_buttons;
        press_buttons(pressed, now);
    }
}

static uint32_t hunger_level(uint32_t now_epoch)
{
    uint32_t age = now_epoch - last_feed_epoch;
    if (age >= 48 * HOUR_SECONDS) {
        return 4;
    }
    if (age >= 24 * HOUR_SECONDS) {
        return 3;
    }
    if (age >= 12 * HOUR_SECONDS) {
        return 2;
    }
    if (age >= 6 * HOUR_SECONDS) {
        return 1;
    }
    return 0;
}

static void render(uint32_t now)
{
    uint32_t unix_low;
    uint32_t unix_high;
    read_seconds(BITLING_EXT_BUS_CHRONO_UNIX_SECONDS_LOW,
                 BITLING_EXT_BUS_CHRONO_UNIX_SECONDS_HIGH,
                 &unix_low, &unix_high);
    (void)unix_high;

    if (mood != MOOD_NONE && now - mood_started >= MOOD_TICKS) {
        mood = MOOD_NONE;
    }

    clear_frame();
    draw_creature(now, hunger_level(unix_low));
    send_frame();
    ++frame_number;
}

int main(void)
{
    /* GPIO1..3 are externally pulled-up buttons; GPIO4 drives the piezo. */
    BITLING_REG32(BITLING_GPIO_DIRECTION) &= ~BUTTON_MASK;
    BITLING_REG32(BITLING_GPIO_DIRECTION) |= PIEZO_BIT;
    BITLING_REG32(BITLING_GPIO_OUTPUT) &= ~PIEZO_BIT;

    uint32_t offline_low;
    uint32_t offline_high;
    uint32_t now_epoch = current_unix_seconds();
    last_feed_epoch = BITLING_REG32(BITLING_SYS_PERSISTENT_WORD);
    if (last_feed_epoch == 0) {
        last_feed_epoch = now_epoch;
        BITLING_REG32(BITLING_SYS_PERSISTENT_WORD) = last_feed_epoch;
    }
    read_seconds(BITLING_EXT_BUS_CHRONO_OFFLINE_SECONDS_LOW,
                 BITLING_EXT_BUS_CHRONO_OFFLINE_SECONDS_HIGH,
                 &offline_low, &offline_high);

    uint32_t now = BITLING_REG32(BITLING_SYS_ELAPSED_TICKS);
    boot_tick = now;
    show_away_sleep = offline_low != 0 || offline_high != 0;
    scan_buttons(now);
    render(now);
    last_frame_tick = now;

    for (;;) {
        now = BITLING_REG32(BITLING_SYS_ELAPSED_TICKS);
        scan_buttons(now);
        service_chirp(now);

        if (now - last_frame_tick >= FRAME_TICKS) {
            render(now);
            last_frame_tick = now;
        }
    }
}
