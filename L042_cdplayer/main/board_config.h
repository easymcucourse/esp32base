#pragma once

/* Pin assignment inherited from tiny386hen board_ili9341.h. */
#define CDPLAYER_I2S_MCLK       I2S_GPIO_UNUSED
#define CDPLAYER_I2S_BCLK       41
#define CDPLAYER_I2S_WS         42
#define CDPLAYER_I2S_DOUT       40

/* Audio CD PCM format. */
#define CDPLAYER_SAMPLE_RATE    44100
#define CDPLAYER_CHANNELS       2
#define CDPLAYER_BITS_PER_SAMPLE 16

/* A/B test switch: 0 = Philips/I2S, 1 = MSB/left-justified. */
#define CDPLAYER_I2S_USE_MSB     1
