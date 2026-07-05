#include <Arduino.h>
#include <SD_MMC.h>

#define MICRO_FLAC_DISABLE_OGG
#define MICRO_FLAC_DISABLE_XTENSA_ASM

#include "driver/i2s.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "micro_flac_adapter.h"

using micro_flac::FLAC_DECODER_END_OF_STREAM;
using micro_flac::FLAC_DECODER_HEADER_READY;
using micro_flac::FLAC_DECODER_NEED_MORE_DATA;
using micro_flac::FLAC_DECODER_SUCCESS;
using micro_flac::FLACDecoder;
using micro_flac::FLACDecoderResult;

// MAX98357A / external I2S DAC pins.
static constexpr int I2S_DOUT = 40;
static constexpr int I2S_BCLK = 41;
static constexpr int I2S_LRCK = 42;

// ESP32-S3 SDMMC 4-bit pins. Change these to match your board.
static constexpr int SD_D0 = 5;
static constexpr int SD_D1 = 4;
static constexpr int SD_D2 = 16;
static constexpr int SD_D3 = 15;
static constexpr int SD_CLK = 7;
static constexpr int SD_CMD = 6;

static constexpr char FLAC_PATH[] = "/test.flac";
static constexpr size_t INPUT_BUFFER_BYTES = 8192;
static constexpr size_t I2S_FRAMES_PER_WRITE = 512;
static constexpr float VOLUME = 0.70f;

#ifndef I2S_COMM_FORMAT_STAND_I2S
#define I2S_COMM_FORMAT_STAND_I2S I2S_COMM_FORMAT_I2S
#endif

static bool i2s_started = false;

static void *audio_alloc(size_t bytes)
{
    void *p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == nullptr) {
        p = heap_caps_malloc(bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    return p;
}

static bool mount_sd()
{
    SD_MMC.setPins(SD_CLK, SD_CMD, SD_D0, SD_D1, SD_D2, SD_D3);
    if (!SD_MMC.begin("/sdcard", false, false, SDMMC_FREQ_DEFAULT)) {
        Serial.println("[ERR] SD_MMC mount failed");
        return false;
    }

    uint64_t mb = SD_MMC.cardSize() / (1024ULL * 1024ULL);
    Serial.printf("[OK] SD mounted, size: %llu MB\n", static_cast<unsigned long long>(mb));
    return true;
}

static bool start_i2s(uint32_t sample_rate)
{
    if (i2s_started) {
        i2s_driver_uninstall(I2S_NUM_0);
        i2s_started = false;
    }

    i2s_config_t i2s_config = {};
    i2s_config.mode = static_cast<i2s_mode_t>(I2S_MODE_MASTER | I2S_MODE_TX);
    i2s_config.sample_rate = sample_rate;
    i2s_config.bits_per_sample = I2S_BITS_PER_SAMPLE_32BIT;
    i2s_config.channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT;
    i2s_config.communication_format = I2S_COMM_FORMAT_STAND_I2S;
    i2s_config.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
    i2s_config.dma_buf_count = 8;
    i2s_config.dma_buf_len = I2S_FRAMES_PER_WRITE;
    i2s_config.use_apll = false;
    i2s_config.tx_desc_auto_clear = true;
    i2s_config.fixed_mclk = 0;

    esp_err_t err = i2s_driver_install(I2S_NUM_0, &i2s_config, 0, nullptr);
    if (err != ESP_OK) {
        Serial.printf("[ERR] i2s_driver_install failed: %s\n", esp_err_to_name(err));
        return false;
    }

    i2s_pin_config_t pin_config = {};
    pin_config.bck_io_num = I2S_BCLK;
    pin_config.ws_io_num = I2S_LRCK;
    pin_config.data_out_num = I2S_DOUT;
    pin_config.data_in_num = I2S_PIN_NO_CHANGE;

    err = i2s_set_pin(I2S_NUM_0, &pin_config);
    if (err != ESP_OK) {
        Serial.printf("[ERR] i2s_set_pin failed: %s\n", esp_err_to_name(err));
        i2s_driver_uninstall(I2S_NUM_0);
        return false;
    }

    i2s_zero_dma_buffer(I2S_NUM_0);
    i2s_started = true;
    Serial.printf("[OK] I2S started: %lu Hz, BCLK=%d LRCK=%d DOUT=%d\n",
                  static_cast<unsigned long>(sample_rate), I2S_BCLK, I2S_LRCK, I2S_DOUT);
    return true;
}

static size_t compact_and_read(File &file, uint8_t *input, size_t &offset, size_t &length)
{
    if (offset > 0 && length > 0) {
        memmove(input, input + offset, length);
    }
    offset = 0;

    size_t space = INPUT_BUFFER_BYTES - length;
    if (space == 0 || !file.available()) {
        return 0;
    }

    size_t n = file.read(input + length, space);
    length += n;
    return n;
}

static int32_t apply_volume(int32_t sample)
{
    return static_cast<int32_t>(static_cast<float>(sample) * VOLUME);
}

static bool write_pcm_to_i2s(const int32_t *pcm, size_t sample_count, uint32_t channels)
{
    if (!i2s_started || channels == 0) {
        return false;
    }

    static int32_t out[I2S_FRAMES_PER_WRITE * 2];
    size_t out_samples = 0;
    const size_t frames = sample_count / channels;

    for (size_t frame = 0; frame < frames; ++frame) {
        int32_t left = 0;
        int32_t right = 0;

        if (channels == 1) {
            left = pcm[frame];
            right = left;
        } else {
            left = pcm[frame * channels];
            right = pcm[frame * channels + 1];
        }

        out[out_samples++] = apply_volume(left);
        out[out_samples++] = apply_volume(right);

        if (out_samples >= I2S_FRAMES_PER_WRITE * 2) {
            size_t written = 0;
            esp_err_t err = i2s_write(I2S_NUM_0, out, out_samples * sizeof(out[0]), &written, portMAX_DELAY);
            if (err != ESP_OK) {
                Serial.printf("[ERR] i2s write failed: %s\n", esp_err_to_name(err));
                return false;
            }
            out_samples = 0;
        }
    }

    if (out_samples > 0) {
        size_t written = 0;
        esp_err_t err = i2s_write(I2S_NUM_0, out, out_samples * sizeof(out[0]), &written, portMAX_DELAY);
        if (err != ESP_OK) {
            Serial.printf("[ERR] i2s write failed: %s\n", esp_err_to_name(err));
            return false;
        }
    }

    return true;
}

static bool play_flac(const char *path)
{
    File file = SD_MMC.open(path, FILE_READ);
    if (!file) {
        Serial.printf("[ERR] open %s failed\n", path);
        return false;
    }

    Serial.printf("[INFO] Playing %s, %u bytes\n", path, static_cast<unsigned>(file.size()));

    FLACDecoder decoder;
    decoder.set_crc_check_enabled(false);

    uint8_t *input = static_cast<uint8_t *>(audio_alloc(INPUT_BUFFER_BYTES));
    if (input == nullptr) {
        Serial.println("[ERR] input buffer alloc failed");
        file.close();
        return false;
    }

    int32_t *pcm = nullptr;
    size_t pcm_samples = 0;
    size_t offset = 0;
    size_t length = 0;
    bool eof = false;
    uint32_t channels = 0;

    compact_and_read(file, input, offset, length);

    while (true) {
        if (length == 0 && eof) {
            break;
        }

        size_t consumed = 0;
        size_t samples_decoded = 0;
        FLACDecoderResult result = decoder.decode(input + offset,
                                                  length,
                                                  pcm,
                                                  pcm_samples,
                                                  consumed,
                                                  samples_decoded);
        offset += consumed;
        length -= consumed;

        if (result == FLAC_DECODER_HEADER_READY) {
            const auto &info = decoder.get_stream_info();
            channels = info.num_channels();
            pcm_samples = decoder.get_output_buffer_size_samples();
            pcm = static_cast<int32_t *>(audio_alloc(pcm_samples * sizeof(int32_t)));
            if (pcm == nullptr) {
                Serial.println("[ERR] PCM buffer alloc failed");
                break;
            }

            Serial.printf("[OK] FLAC: %lu Hz, %lu ch, %lu bit, max block=%lu\n",
                          static_cast<unsigned long>(info.sample_rate()),
                          static_cast<unsigned long>(info.num_channels()),
                          static_cast<unsigned long>(info.bits_per_sample()),
                          static_cast<unsigned long>(info.max_block_size()));

            if (!start_i2s(info.sample_rate())) {
                break;
            }
        } else if (result == FLAC_DECODER_SUCCESS) {
            if (!write_pcm_to_i2s(pcm, samples_decoded, channels)) {
                break;
            }
        } else if (result == FLAC_DECODER_NEED_MORE_DATA) {
            size_t n = compact_and_read(file, input, offset, length);
            if (n == 0) {
                eof = true;
            }
        } else if (result == FLAC_DECODER_END_OF_STREAM) {
            Serial.println("[OK] End of stream");
            break;
        } else {
            Serial.printf("[ERR] decode failed: %d\n", result);
            break;
        }

        yield();
    }

    if (pcm != nullptr) {
        heap_caps_free(pcm);
    }
    heap_caps_free(input);
    file.close();
    return true;
}

void setup()
{
    Serial.begin(115200);
    delay(1000);
    Serial.println();
    Serial.println("L035 ESP32-S3 Arduino FLAC player");

    if (!psramFound()) {
        Serial.println("[WARN] PSRAM not found; small FLAC files may still play, large frames may fail");
    } else {
        Serial.printf("[OK] PSRAM: %u bytes\n", ESP.getPsramSize());
    }

    if (!mount_sd()) {
        return;
    }
}

void loop()
{
    play_flac(FLAC_PATH);
    Serial.println("[INFO] replay after 2 seconds");
    delay(2000);
}

#include "micro-flac/src/crc.cpp"
#include "micro-flac/src/decorrelation.cpp"
#include "micro_flac_overlay/frame_header.cpp"
#include "micro-flac/src/lpc.cpp"
#include "micro-flac/src/pcm_packing.cpp"
#include "micro_flac_overlay/flac_decoder.cpp"
