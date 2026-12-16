#include <stdint.h>

#include "bitling_mmio.h"

#define SAMPLE_COUNT UINT32_C(64)
#define SAMPLES_PER_NOTE UINT32_C(12000)
#define REST UINT32_C(0xff)
/* About 30% feedback with the echo's 0..3.3V -> 0..0.95 mapping. */
#define ECHO_FEEDBACK_CV UINT32_C(1229)

/* ADC0..2 are PITCH/ECHO/MIX; ADC3 monitors echo OUT.
   DAC0 feeds echo IN, DAC1/2 drive its CV pins, and DAC3 drives the speaker. */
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

static const uint32_t note_steps[27] = {
     5852466,  6200470,  6569170,  6959793,  7373645,  7812103,
     8276635,  8768789,  9290207,  9842633, 10427908, 11047985,
    11704931, 12400940, 13138341, 13919586, 14747289, 15624205,
    16553269, 17537577, 18580418, 19685267, 20855815, 22095965,
    23409858, 24801884, 26276677
};

static const uint8_t phrase[16] = {
    0, REST, 4, REST, 7, REST, 11, 7,
    4, REST, 2, REST, 7, 9, 4, REST
};

static uint32_t pitch = UINT32_C(2048);
static uint32_t echo = UINT32_C(2048);
static uint32_t mix = UINT32_C(2048);
static uint32_t phase;
static uint32_t phrase_step;
static uint32_t samples_left = SAMPLES_PER_NOTE;
/* Keep DAC queue depth small and consume one echo-return sample per output tick. */
static uint32_t audio_tick;
static uint32_t audio_clock_started;

static uint32_t read_adc(uint32_t count_address, uint32_t pop_address,
                         uint32_t previous)
{
    while (BITLING_REG32(count_address) != 0) {
        previous = BITLING_REG32(pop_address) & UINT32_C(0x0fff);
    }
    return previous;
}

static uint32_t read_echo_sample(void)
{
    /* Do not block or reuse stale wet samples while the echo path warms up. */
    if (BITLING_REG32(BITLING_ADC3_FIFO_COUNT) == 0) {
        return UINT32_C(2048);
    }
    return BITLING_REG32(BITLING_ADC3_FIFO_POP) & UINT32_C(0x0fff);
}

static uint32_t minimum(uint32_t a, uint32_t b)
{
    return a < b ? a : b;
}

static uint32_t next_dry_sample(void)
{
    uint32_t note = phrase[phrase_step];
    uint32_t sample = UINT32_C(2048);

    if (note != REST) {
        uint32_t pitch_index = pitch >> 8;
        uint32_t note_index = pitch_index + note;
        phase += note_steps[note_index];
        sample = sine_table[phase >> 26];
    }

    if (samples_left == 1) {
        samples_left = SAMPLES_PER_NOTE;
        phrase_step = (phrase_step + 1) & UINT32_C(0x0f);
    } else {
        --samples_left;
    }

    return sample;
}

int main(void)
{
    for (;;) {
        pitch = read_adc(BITLING_ADC_FIFO_COUNT, BITLING_ADC_FIFO_POP, pitch);
        echo = read_adc(BITLING_ADC1_FIFO_COUNT, BITLING_ADC1_FIFO_POP, echo);
        mix = read_adc(BITLING_ADC2_FIFO_COUNT, BITLING_ADC2_FIFO_POP, mix);

        uint32_t now = BITLING_REG32(BITLING_SYS_ELAPSED_TICKS);
        if (audio_clock_started == 0) {
            audio_tick = now;
            audio_clock_started = 1;
        }

        uint32_t slots = BITLING_REG32(BITLING_DAC_FIFO_FREE);
        slots = minimum(slots, BITLING_REG32(BITLING_DAC1_FIFO_FREE));
        slots = minimum(slots, BITLING_REG32(BITLING_DAC2_FIFO_FREE));
        slots = minimum(slots, BITLING_REG32(BITLING_DAC3_FIFO_FREE));

        while (slots != 0) {
            now = BITLING_REG32(BITLING_SYS_ELAPSED_TICKS);
            if (now == audio_tick) {
                break;
            }

            uint32_t dry = next_dry_sample();
            uint32_t wet = read_echo_sample();
            uint32_t dry_weight = UINT32_C(4095) - mix;
            uint32_t speaker =
                (dry * dry_weight + wet * mix) / UINT32_C(4095);

            BITLING_REG32(BITLING_DAC_FIFO_PUSH) = dry;
            BITLING_REG32(BITLING_DAC1_FIFO_PUSH) = echo;
            BITLING_REG32(BITLING_DAC2_FIFO_PUSH) = ECHO_FEEDBACK_CV;
            BITLING_REG32(BITLING_DAC3_FIFO_PUSH) = speaker;
            ++audio_tick;
            --slots;
        }
    }
}
