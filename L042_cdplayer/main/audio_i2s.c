#include "audio_i2s.h"

#include <stdbool.h>
#include "board_config.h"
#include "driver/i2s_std.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"

static const char *TAG = "cd_i2s";
static i2s_chan_handle_t s_tx_chan;
static unsigned s_volume_percent = 100;

void audio_i2s_set_volume(unsigned percent)
{
    s_volume_percent = percent > 100 ? 100 : percent;
}

esp_err_t audio_i2s_init(void)
{
    i2s_chan_config_t chan_cfg =
        I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    esp_err_t err = i2s_new_channel(&chan_cfg, &s_tx_chan, NULL);
    if (err != ESP_OK) {
        return err;
    }

    i2s_std_slot_config_t slot_cfg =
#if CDPLAYER_I2S_USE_MSB
        I2S_STD_MSB_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                        I2S_SLOT_MODE_STEREO);
#else
        I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                            I2S_SLOT_MODE_STEREO);
#endif
    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(CDPLAYER_SAMPLE_RATE),
        .slot_cfg = slot_cfg,
        .gpio_cfg = {
            .mclk = CDPLAYER_I2S_MCLK,
            .bclk = CDPLAYER_I2S_BCLK,
            .ws = CDPLAYER_I2S_WS,
            .dout = CDPLAYER_I2S_DOUT,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };

    err = i2s_channel_init_std_mode(s_tx_chan, &std_cfg);
    if (err != ESP_OK) {
        i2s_del_channel(s_tx_chan);
        s_tx_chan = NULL;
        return err;
    }
    err = i2s_channel_enable(s_tx_chan);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "I2S ready: 44100 Hz, stereo, 16-bit, format=%s, BCLK=%d WS=%d DOUT=%d",
#if CDPLAYER_I2S_USE_MSB
                 "MSB",
#else
                 "Philips",
#endif
                 CDPLAYER_I2S_BCLK, CDPLAYER_I2S_WS, CDPLAYER_I2S_DOUT);
    }
    return err;
}

esp_err_t audio_i2s_write(const int16_t *samples, size_t frame_count,
                          size_t *frames_written, uint32_t timeout_ms)
{
    if (!s_tx_chan || !samples) {
        return ESP_ERR_INVALID_STATE;
    }

    const size_t sample_count = frame_count * CDPLAYER_CHANNELS;
    const size_t byte_count = sample_count * sizeof(int16_t);
    size_t bytes_written = 0;
    esp_err_t err;

    if (s_volume_percent == 100) {
        err = i2s_channel_write(s_tx_chan, samples, byte_count, &bytes_written,
                                pdMS_TO_TICKS(timeout_ms));
    } else {
        int16_t scaled[256 * CDPLAYER_CHANNELS];
        size_t done = 0;
        err = ESP_OK;
        while (done < frame_count && err == ESP_OK) {
            size_t frames = frame_count - done;
            if (frames > 256) {
                frames = 256;
            }
            for (size_t i = 0; i < frames * CDPLAYER_CHANNELS; ++i) {
                scaled[i] = (int32_t)samples[done * CDPLAYER_CHANNELS + i] *
                            (int32_t)s_volume_percent / 100;
            }
            size_t chunk_bytes = 0;
            err = i2s_channel_write(s_tx_chan, scaled,
                                    frames * CDPLAYER_CHANNELS * sizeof(int16_t),
                                    &chunk_bytes, pdMS_TO_TICKS(timeout_ms));
            bytes_written += chunk_bytes;
            done += chunk_bytes / (CDPLAYER_CHANNELS * sizeof(int16_t));
        }
    }

    if (frames_written) {
        *frames_written = bytes_written /
                          (CDPLAYER_CHANNELS * sizeof(int16_t));
    }
    return err;
}

esp_err_t audio_i2s_play_startup_tone(void)
{
    enum { TONE_HZ = 880, DURATION_MS = 80, BLOCK_FRAMES = 128 };
    int16_t block[BLOCK_FRAMES * CDPLAYER_CHANNELS];
    const unsigned total_frames = CDPLAYER_SAMPLE_RATE * DURATION_MS / 1000;
    const unsigned half_period = CDPLAYER_SAMPLE_RATE / TONE_HZ / 2;

    for (unsigned offset = 0; offset < total_frames; offset += BLOCK_FRAMES) {
        unsigned frames = total_frames - offset;
        if (frames > BLOCK_FRAMES) {
            frames = BLOCK_FRAMES;
        }
        for (unsigned i = 0; i < frames; ++i) {
            int16_t sample = ((offset + i) / half_period) & 1 ? -1800 : 1800;
            block[i * 2] = sample;
            block[i * 2 + 1] = sample;
        }
        esp_err_t err = audio_i2s_write(block, frames, NULL, 1000);
        if (err != ESP_OK) {
            return err;
        }
    }
    return ESP_OK;
}
