#ifndef BITLING_WAVE_H
#define BITLING_WAVE_H

#include <stdint.h>

/* M0 PWM period and duty values are measured in 96 kHz simulation samples.
   Each channel begins its phase at absolute sample zero. PWM0 overrides
   GPIO14 and PWM1 overrides GPIO15 only while its ENABLE bit is set; otherwise
   the GPIO pin behaves normally. */
#define BITLING_PWM_BASE UINT32_C(0x40007000)
#define BITLING_PWM_CHANNEL_STRIDE UINT32_C(0x0c)
#define BITLING_PWM0_GPIO UINT32_C(14)
#define BITLING_PWM1_GPIO UINT32_C(15)
#define BITLING_PWM_PERIOD(channel) \
    (BITLING_PWM_BASE + (uint32_t)(channel) * BITLING_PWM_CHANNEL_STRIDE)
#define BITLING_PWM_DUTY(channel) \
    (BITLING_PWM_PERIOD(channel) + UINT32_C(0x04))
#define BITLING_PWM_CONTROL(channel) \
    (BITLING_PWM_PERIOD(channel) + UINT32_C(0x08))
#define BITLING_PWM_ENABLE UINT32_C(0x00000001)

/* DSP1/SOC1 DMA transfers LEN bytes. Peripheral endpoints transfer aligned
   little-endian words; set FIXED on a FIFO endpoint and increment the other.
   Writing START executes the transfer and leaves DONE or ERROR in STATUS. */
#define BITLING_DMA_BASE UINT32_C(0x40009000)
#define BITLING_DMA_SOURCE (BITLING_DMA_BASE + UINT32_C(0x00))
#define BITLING_DMA_DESTINATION (BITLING_DMA_BASE + UINT32_C(0x04))
#define BITLING_DMA_LENGTH (BITLING_DMA_BASE + UINT32_C(0x08))
#define BITLING_DMA_CONTROL (BITLING_DMA_BASE + UINT32_C(0x0c))
#define BITLING_DMA_START UINT32_C(0x00000001)
#define BITLING_DMA_SOURCE_FIXED UINT32_C(0x00000002)
#define BITLING_DMA_DESTINATION_FIXED UINT32_C(0x00000004)
#define BITLING_DMA_STATUS_BUSY UINT32_C(0x00000001)
#define BITLING_DMA_STATUS_DONE UINT32_C(0x00000002)
#define BITLING_DMA_STATUS_ERROR UINT32_C(0x00000004)

#endif
