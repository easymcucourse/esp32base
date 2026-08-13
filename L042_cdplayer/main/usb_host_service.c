#include "usb_host_service.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "audio_i2s.h"
#include "esp_intr_alloc.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "usb/usb_host.h"
#include "usb/usb_types_ch9.h"

static const char *TAG = "cd_usb";
static TaskHandle_t s_client_task;
static uint8_t s_new_device_address;
static usb_device_handle_t s_device;
static usb_host_client_handle_t s_client;
static bool s_device_gone;
static uint8_t s_msc_interface;
static uint8_t s_bulk_in;
static uint8_t s_bulk_out;
static uint16_t s_bulk_in_mps = 64;

#define CD_SECTOR_BYTES 2352
#define CD_READ_SECTORS 8
#define TOC_BUFFER_BYTES 804
#define AUDIO_BUFFER_COUNT 48
#define AUDIO_PREFILL_BLOCKS 24

typedef struct {
    uint8_t *data;
    size_t bytes;
    uint8_t track;
} audio_buffer_t;

static audio_buffer_t s_audio_buffers[AUDIO_BUFFER_COUNT];
static QueueHandle_t s_audio_free_queue;
static QueueHandle_t s_audio_ready_queue;
static TaskHandle_t s_audio_task;
static bool s_audio_stream_started;
static volatile bool s_audio_production_done;
static volatile esp_err_t s_audio_stream_error;
static unsigned s_audio_underruns;
static unsigned s_audio_min_ready = AUDIO_BUFFER_COUNT;

typedef struct __attribute__((packed)) {
    uint32_t signature;
    uint32_t tag;
    uint32_t transfer_length;
    uint8_t flags;
    uint8_t lun;
    uint8_t command_length;
    uint8_t command[16];
} bot_cbw_t;

typedef struct __attribute__((packed)) {
    uint32_t signature;
    uint32_t tag;
    uint32_t residue;
    uint8_t status;
} bot_csw_t;

typedef struct {
    bool done;
} transfer_wait_t;

static void transfer_done(usb_transfer_t *transfer)
{
    transfer_wait_t *wait = transfer->context;
    wait->done = true;
}

static esp_err_t control_no_data(uint8_t request_type, uint8_t request,
                                 uint16_t value, uint16_t index)
{
    usb_transfer_t *transfer = NULL;
    transfer_wait_t wait = { 0 };
    esp_err_t err = usb_host_transfer_alloc(USB_SETUP_PACKET_SIZE, 0,
                                             &transfer);
    if (err != ESP_OK) {
        return err;
    }
    usb_setup_packet_t *setup = (usb_setup_packet_t *)transfer->data_buffer;
    setup->bmRequestType = request_type;
    setup->bRequest = request;
    setup->wValue = value;
    setup->wIndex = index;
    setup->wLength = 0;
    transfer->device_handle = s_device;
    transfer->num_bytes = USB_SETUP_PACKET_SIZE;
    transfer->callback = transfer_done;
    transfer->context = &wait;
    err = usb_host_transfer_submit_control(s_client, transfer);
    while (err == ESP_OK && !wait.done) {
        esp_err_t event_err =
            usb_host_client_handle_events(s_client, pdMS_TO_TICKS(1000));
        if (event_err != ESP_OK && event_err != ESP_ERR_TIMEOUT) {
            err = event_err;
        }
    }
    if (err == ESP_OK && transfer->status != USB_TRANSFER_STATUS_COMPLETED) {
        err = ESP_FAIL;
    }
    usb_host_transfer_free(transfer);
    return err;
}

static esp_err_t clear_endpoint_halt(uint8_t endpoint)
{
    esp_err_t err = control_no_data(
        USB_BM_REQUEST_TYPE_DIR_OUT | USB_BM_REQUEST_TYPE_TYPE_STANDARD |
            USB_BM_REQUEST_TYPE_RECIP_ENDPOINT,
        USB_B_REQUEST_CLEAR_FEATURE, 0, endpoint);
    if (err == ESP_OK) {
        err = usb_host_endpoint_clear(s_device, endpoint);
    }
    ESP_LOGW(TAG, "clear endpoint halt 0x%02x: %s", endpoint,
             esp_err_to_name(err));
    return err;
}

static esp_err_t bot_reset_recovery(void)
{
    ESP_LOGW(TAG, "performing USB MSC BOT reset recovery");
    esp_err_t err = control_no_data(
        USB_BM_REQUEST_TYPE_DIR_OUT | USB_BM_REQUEST_TYPE_TYPE_CLASS |
            USB_BM_REQUEST_TYPE_RECIP_INTERFACE,
        0xff, 0, s_msc_interface);
    if (err != ESP_OK) {
        return err;
    }
    esp_err_t in_err = clear_endpoint_halt(s_bulk_in);
    esp_err_t out_err = clear_endpoint_halt(s_bulk_out);
    return in_err != ESP_OK ? in_err : out_err;
}

static esp_err_t bulk_transfer(uint8_t endpoint, void *data, size_t length,
                               size_t request_length, size_t *actual)
{
    usb_transfer_t *transfer = NULL;
    transfer_wait_t wait = { 0 };
    esp_err_t err = usb_host_transfer_alloc(request_length, 0, &transfer);
    if (err != ESP_OK) {
        return err;
    }
    if (!(endpoint & USB_B_ENDPOINT_ADDRESS_EP_DIR_MASK)) {
        memcpy(transfer->data_buffer, data, length);
    }
    transfer->device_handle = s_device;
    transfer->bEndpointAddress = endpoint;
    transfer->num_bytes = request_length;
    transfer->callback = transfer_done;
    transfer->context = &wait;
    err = usb_host_transfer_submit(transfer);
    while (err == ESP_OK && !wait.done) {
        esp_err_t event_err =
            usb_host_client_handle_events(s_client, pdMS_TO_TICKS(1000));
        if (event_err != ESP_OK && event_err != ESP_ERR_TIMEOUT) {
            err = event_err;
        }
    }
    if (err == ESP_OK && transfer->status != USB_TRANSFER_STATUS_COMPLETED) {
        ESP_LOGE(TAG, "bulk endpoint 0x%02x failed, status=%d", endpoint,
                 transfer->status);
        if (transfer->status == USB_TRANSFER_STATUS_STALL) {
            err = ESP_ERR_NOT_FINISHED;
        } else {
            err = ESP_FAIL;
        }
    }
    if (err == ESP_OK && (endpoint & USB_B_ENDPOINT_ADDRESS_EP_DIR_MASK)) {
        size_t copy = transfer->actual_num_bytes;
        if (copy > length) {
            copy = length;
        }
        memcpy(data, transfer->data_buffer, copy);
    }
    if (actual) {
        *actual = transfer->actual_num_bytes;
    }
    usb_host_transfer_free(transfer);
    return err;
}

static uint32_t read_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

static void write_be32(uint8_t *p, uint32_t value)
{
    p[0] = value >> 24;
    p[1] = value >> 16;
    p[2] = value >> 8;
    p[3] = value;
}

static esp_err_t bot_scsi_command(const uint8_t *command, uint8_t command_length,
                                  void *data, size_t data_length,
                                  size_t *actual_data)
{
    static uint32_t next_tag = 1;
    bot_cbw_t cbw = {
        .signature = 0x43425355,
        .tag = next_tag++,
        .transfer_length = data_length,
        .flags = data_length ? 0x80 : 0,
        .lun = 0,
        .command_length = command_length,
    };
    bot_csw_t csw = { 0 };
    size_t actual = 0;
    memcpy(cbw.command, command, command_length);

    esp_err_t err = bulk_transfer(s_bulk_out, &cbw, sizeof(cbw), sizeof(cbw),
                                  NULL);
    bool data_stalled = false;
    if (err == ESP_OK && data_length) {
        size_t request_length =
            (data_length + s_bulk_in_mps - 1) / s_bulk_in_mps * s_bulk_in_mps;
        err = bulk_transfer(s_bulk_in, data, data_length, request_length,
                            &actual);
        if (err == ESP_ERR_NOT_FINISHED) {
            data_stalled = true;
            err = clear_endpoint_halt(s_bulk_in);
        }
    }
    if (err == ESP_OK) {
        err = bulk_transfer(s_bulk_in, &csw, sizeof(csw), 64, &actual);
    }
    if (err == ESP_OK &&
        (actual < sizeof(csw) || csw.signature != 0x53425355 ||
         csw.tag != cbw.tag || csw.status > 1)) {
        ESP_LOGE(TAG, "invalid BOT CSW: bytes=%u signature=%08lx status=%u",
                 (unsigned)actual, (unsigned long)csw.signature, csw.status);
        err = ESP_ERR_INVALID_RESPONSE;
    }
    if (actual_data) {
        *actual_data = csw.residue <= data_length ? data_length - csw.residue : 0;
    }
    if (err == ESP_OK && csw.status == 1) {
        err = ESP_FAIL;
    }
    if (err == ESP_OK && data_stalled) {
        err = ESP_ERR_INVALID_RESPONSE;
    }
    if (err == ESP_ERR_NOT_FINISHED || (data_stalled && err != ESP_FAIL) ||
        (actual >= sizeof(csw) && csw.status == 2)) {
        esp_err_t reset_err = bot_reset_recovery();
        if (reset_err != ESP_OK) {
            ESP_LOGE(TAG, "BOT reset recovery failed: %s",
                     esp_err_to_name(reset_err));
        }
    }
    return err;
}

static esp_err_t scsi_request_sense(uint8_t *sense_key, uint8_t *asc,
                                    uint8_t *ascq)
{
    const uint8_t command[6] = { 0x03, 0, 0, 0, 18, 0 };
    uint8_t response[18] = { 0 };
    size_t actual = 0;
    esp_err_t err = bot_scsi_command(command, sizeof(command), response,
                                     sizeof(response), &actual);
    if (err == ESP_OK && actual >= 14) {
        *sense_key = response[2] & 0x0f;
        *asc = response[12];
        *ascq = response[13];
    }
    return err;
}

static esp_err_t wait_for_disc(void)
{
    const uint8_t command[6] = { 0 };
    for (unsigned attempt = 0; attempt < 60 && !s_device_gone; ++attempt) {
        esp_err_t err = bot_scsi_command(command, sizeof(command), NULL, 0,
                                         NULL);
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "optical disc is ready");
            return ESP_OK;
        }
        uint8_t key = 0, asc = 0, ascq = 0;
        if (scsi_request_sense(&key, &asc, &ascq) == ESP_OK) {
            ESP_LOGI(TAG, "waiting for disc: sense=%02x/%02x/%02x",
                     key, asc, ascq);
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    return s_device_gone ? ESP_ERR_INVALID_STATE : ESP_ERR_TIMEOUT;
}

static esp_err_t probe_scsi_cdrom(void)
{
    const uint8_t command[6] = { 0x12, 0, 0, 0, 36, 0 };
    uint8_t inquiry[36] = { 0 };
    size_t actual = 0;

    esp_err_t err = usb_host_interface_claim(s_client, s_device,
                                              s_msc_interface, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "cannot claim MSC interface: %s", esp_err_to_name(err));
        return err;
    }
    err = bot_scsi_command(command, sizeof(command), inquiry,
                           sizeof(inquiry), &actual);
    if (err == ESP_OK && actual < sizeof(inquiry)) {
        ESP_LOGE(TAG, "short SCSI INQUIRY response: %u bytes", (unsigned)actual);
        err = ESP_ERR_INVALID_RESPONSE;
    }
    if (err == ESP_OK) {
        char vendor[9] = { 0 };
        char product[17] = { 0 };
        char revision[5] = { 0 };
        memcpy(vendor, inquiry + 8, 8);
        memcpy(product, inquiry + 16, 16);
        memcpy(revision, inquiry + 32, 4);
        uint8_t peripheral_type = inquiry[0] & 0x1f;
        ESP_LOGI(TAG, "SCSI INQUIRY: type=0x%02x removable=%u vendor='%s' product='%s' rev='%s'",
                 peripheral_type, (inquiry[1] >> 7) & 1, vendor, product,
                 revision);
        if (peripheral_type == 0x05) {
            ESP_LOGI(TAG, "CD/DVD optical drive confirmed");
        } else {
            ESP_LOGW(TAG, "SCSI device is not CD/DVD (expected type 0x05)");
            err = ESP_ERR_NOT_SUPPORTED;
        }
    }
    if (err != ESP_OK) {
        usb_host_interface_release(s_client, s_device, s_msc_interface);
    }
    return err;
}

static esp_err_t read_toc(uint8_t *toc, size_t capacity, size_t *toc_size)
{
    uint8_t command[10] = { 0x43, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    uint8_t header[4] = { 0 };
    size_t actual = 0;
    command[8] = sizeof(header);
    esp_err_t err = bot_scsi_command(command, sizeof(command), header,
                                     sizeof(header), &actual);
    if (err != ESP_OK || actual < sizeof(header)) {
        return err != ESP_OK ? err : ESP_ERR_INVALID_RESPONSE;
    }
    size_t requested = (((size_t)header[0] << 8) | header[1]) + 2;
    if (requested < 12) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (requested > capacity) {
        requested = capacity;
    }
    command[7] = requested >> 8;
    command[8] = requested;
    actual = 0;
    err = bot_scsi_command(command, sizeof(command), toc, requested,
                                     &actual);
    if (err != ESP_OK) {
        return err;
    }
    if (actual < 4) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    size_t reported = (((size_t)toc[0] << 8) | toc[1]) + 2;
    *toc_size = reported < actual ? reported : actual;
    return *toc_size >= 12 ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}

static esp_err_t read_cd_audio(uint32_t lba, uint32_t sectors, uint8_t *pcm)
{
    uint8_t command[12] = { 0xBE, 0x04, 0, 0, 0, 0, 0, 0, 0, 0x10, 0, 0 };
    write_be32(command + 2, lba);
    command[6] = sectors >> 16;
    command[7] = sectors >> 8;
    command[8] = sectors;
    size_t expected = sectors * CD_SECTOR_BYTES;
    size_t actual = 0;
    esp_err_t err = bot_scsi_command(command, sizeof(command), pcm, expected,
                                     &actual);
    if (err == ESP_OK && actual != expected) {
        ESP_LOGE(TAG, "READ CD short transfer: %u/%u bytes",
                 (unsigned)actual, (unsigned)expected);
        return ESP_ERR_INVALID_RESPONSE;
    }
    return err;
}

static void diagnose_cd_pcm_byte_order(const uint8_t *pcm, size_t bytes)
{
    static bool logged;
    if (logged || bytes < 8) {
        return;
    }
    uint64_t le_delta = 0, be_delta = 0, le_level = 0, be_level = 0;
    int16_t prev_le[2] = { 0 }, prev_be[2] = { 0 };
    size_t frames = bytes / 4;
    for (size_t frame = 0; frame < frames; ++frame) {
        for (size_t channel = 0; channel < 2; ++channel) {
            const uint8_t *p = pcm + frame * 4 + channel * 2;
            int16_t le = (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
            int16_t be = (int16_t)(((uint16_t)p[0] << 8) | p[1]);
            int32_t le_abs = le < 0 ? -(int32_t)le : le;
            int32_t be_abs = be < 0 ? -(int32_t)be : be;
            le_level += le_abs;
            be_level += be_abs;
            if (frame) {
                int32_t ld = (int32_t)le - prev_le[channel];
                int32_t bd = (int32_t)be - prev_be[channel];
                le_delta += ld < 0 ? -ld : ld;
                be_delta += bd < 0 ? -bd : bd;
            }
            prev_le[channel] = le;
            prev_be[channel] = be;
        }
    }
    if (le_level / (frames * 2) < 1000 || be_level / (frames * 2) < 1000) {
        return;
    }
    logged = true;
    ESP_LOGI(TAG, "raw CD bytes: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x",
             pcm[0], pcm[1], pcm[2], pcm[3], pcm[4], pcm[5], pcm[6], pcm[7],
             pcm[8], pcm[9], pcm[10], pcm[11], pcm[12], pcm[13], pcm[14], pcm[15]);
    ESP_LOGI(TAG, "PCM byte-order smoothness (lower is better): LE=%llu BE=%llu",
             (unsigned long long)(le_delta * 1000 / (le_level + 1)),
             (unsigned long long)(be_delta * 1000 / (be_level + 1)));
}

static void audio_output_task(void *arg)
{
    (void)arg;
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    ESP_LOGI(TAG, "audio consumer started with %u buffered blocks (%.1f seconds)",
             (unsigned)uxQueueMessagesWaiting(s_audio_ready_queue),
             (double)uxQueueMessagesWaiting(s_audio_ready_queue) *
                 CD_READ_SECTORS / 75.0);

    while (true) {
        audio_buffer_t *buffer = NULL;
        if (xQueueReceive(s_audio_ready_queue, &buffer,
                          pdMS_TO_TICKS(100)) != pdTRUE) {
            if (s_audio_production_done) {
                ESP_LOGI(TAG, "audio playback drained; underruns=%u min_ready=%u",
                         s_audio_underruns, s_audio_min_ready);
                s_audio_stream_started = false;
                ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
                ESP_LOGI(TAG, "audio consumer resumed");
                continue;
            }
            ++s_audio_underruns;
            ESP_LOGW(TAG, "audio buffer underrun #%u", s_audio_underruns);
            continue;
        }
        unsigned ready = uxQueueMessagesWaiting(s_audio_ready_queue);
        if (ready < s_audio_min_ready) {
            s_audio_min_ready = ready;
        }
        size_t frames_written = 0;
        esp_err_t err = audio_i2s_write((const int16_t *)buffer->data,
                                        buffer->bytes / 4,
                                        &frames_written, 2000);
        if (err != ESP_OK || frames_written != buffer->bytes / 4) {
            ESP_LOGE(TAG, "I2S consumer failed: %s frames=%u/%u",
                     esp_err_to_name(err), (unsigned)frames_written,
                     (unsigned)(buffer->bytes / 4));
            s_audio_stream_error = err == ESP_OK ? ESP_FAIL : err;
        }
        xQueueSend(s_audio_free_queue, &buffer, portMAX_DELAY);
    }
}

static esp_err_t audio_buffering_init(void)
{
    if (s_audio_free_queue) {
        return ESP_OK;
    }
    s_audio_free_queue = xQueueCreate(AUDIO_BUFFER_COUNT,
                                      sizeof(audio_buffer_t *));
    s_audio_ready_queue = xQueueCreate(AUDIO_BUFFER_COUNT,
                                       sizeof(audio_buffer_t *));
    if (!s_audio_free_queue || !s_audio_ready_queue) {
        return ESP_ERR_NO_MEM;
    }

    const size_t block_bytes = CD_READ_SECTORS * CD_SECTOR_BYTES;
    for (unsigned i = 0; i < AUDIO_BUFFER_COUNT; ++i) {
        s_audio_buffers[i].data = heap_caps_malloc(
            block_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_audio_buffers[i].data) {
            ESP_LOGE(TAG, "cannot allocate PSRAM audio block %u", i);
            return ESP_ERR_NO_MEM;
        }
        audio_buffer_t *buffer = &s_audio_buffers[i];
        xQueueSend(s_audio_free_queue, &buffer, 0);
    }
    BaseType_t ok = xTaskCreatePinnedToCore(audio_output_task, "cd_i2s_output",
                                            4096, NULL, 5,
                                            &s_audio_task, 1);
    if (ok != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "PSRAM audio buffer: %u blocks, %u bytes, %.1f seconds",
             AUDIO_BUFFER_COUNT, (unsigned)(AUDIO_BUFFER_COUNT * block_bytes),
             (double)AUDIO_BUFFER_COUNT * CD_READ_SECTORS / 75.0);
    return ESP_OK;
}

static esp_err_t play_audio_track(uint8_t track, uint32_t start_lba,
                                  uint32_t end_lba)
{
    ESP_LOGI(TAG, "playing track %u: LBA %lu..%lu (%lu seconds)", track,
             (unsigned long)start_lba, (unsigned long)end_lba,
             (unsigned long)((end_lba - start_lba) / 75));

    esp_err_t err = ESP_OK;
    uint32_t lba = start_lba;
    uint32_t next_progress_lba = start_lba + 750;
    while (lba < end_lba && !s_device_gone) {
        if (s_audio_stream_error != ESP_OK) {
            err = s_audio_stream_error;
            break;
        }
        audio_buffer_t *buffer = NULL;
        if (xQueueReceive(s_audio_free_queue, &buffer,
                          pdMS_TO_TICKS(2000)) != pdTRUE) {
            ESP_LOGE(TAG, "audio producer timed out waiting for a free block");
            err = ESP_ERR_TIMEOUT;
            break;
        }
        uint32_t sectors = end_lba - lba;
        if (sectors > CD_READ_SECTORS) {
            sectors = CD_READ_SECTORS;
        }
        err = read_cd_audio(lba, sectors, buffer->data);
        if (err != ESP_OK) {
            xQueueSend(s_audio_free_queue, &buffer, portMAX_DELAY);
            uint8_t key = 0, asc = 0, ascq = 0;
            scsi_request_sense(&key, &asc, &ascq);
            ESP_LOGE(TAG, "READ CD failed at LBA %lu: %s sense=%02x/%02x/%02x",
                     (unsigned long)lba, esp_err_to_name(err), key, asc, ascq);
            break;
        }
        size_t bytes = sectors * CD_SECTOR_BYTES;
        diagnose_cd_pcm_byte_order(buffer->data, bytes);
        buffer->bytes = bytes;
        buffer->track = track;
        xQueueSend(s_audio_ready_queue, &buffer, portMAX_DELAY);
        if (!s_audio_stream_started &&
            uxQueueMessagesWaiting(s_audio_ready_queue) >= AUDIO_PREFILL_BLOCKS) {
            s_audio_stream_started = true;
            xTaskNotifyGive(s_audio_task);
        }
        lba += sectors;
        if (lba >= next_progress_lba) {
            ESP_LOGI(TAG, "track %u progress: %lu/%lu seconds", track,
                     (unsigned long)((lba - start_lba) / 75),
                     (unsigned long)((end_lba - start_lba) / 75));
            next_progress_lba += 750;
        }
    }
    if (err == ESP_OK && !s_device_gone) {
        ESP_LOGI(TAG, "track %u fully queued", track);
    }
    return err;
}

static esp_err_t play_disc(void)
{
    esp_err_t err = wait_for_disc();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "disc did not become ready: %s", esp_err_to_name(err));
        return err;
    }
    uint8_t *toc = calloc(1, TOC_BUFFER_BYTES);
    if (!toc) {
        return ESP_ERR_NO_MEM;
    }
    size_t toc_size = 0;
    err = read_toc(toc, TOC_BUFFER_BYTES, &toc_size);
    if (err != ESP_OK) {
        uint8_t key = 0, asc = 0, ascq = 0;
        if (scsi_request_sense(&key, &asc, &ascq) == ESP_OK) {
            ESP_LOGE(TAG, "READ TOC sense=%02x/%02x/%02x", key, asc, ascq);
        }
        free(toc);
        return err;
    }
    ESP_LOGI(TAG, "TOC: first track=%u last track=%u bytes=%u",
             toc[2], toc[3], (unsigned)toc_size);

    err = audio_buffering_init();
    if (err != ESP_OK) {
        free(toc);
        return err;
    }
    s_audio_production_done = false;
    s_audio_stream_error = ESP_OK;
    s_audio_underruns = 0;
    s_audio_min_ready = AUDIO_BUFFER_COUNT;

    size_t descriptor_count = (toc_size - 4) / 8;
    unsigned audio_tracks = 0;
    for (size_t i = 0; i + 1 < descriptor_count && !s_device_gone; ++i) {
        const uint8_t *desc = toc + 4 + i * 8;
        const uint8_t *next = desc + 8;
        uint8_t track = desc[2];
        uint8_t control = desc[1] & 0x0f;
        uint32_t start_lba = read_be32(desc + 4);
        uint32_t end_lba = read_be32(next + 4);
        if (track == 0xaa) {
            break;
        }
        ESP_LOGI(TAG, "track %u: %s start=%lu end=%lu", track,
                 (control & 0x04) ? "data" : "audio",
                 (unsigned long)start_lba, (unsigned long)end_lba);
        if (!(control & 0x04)) {
            ++audio_tracks;
            err = play_audio_track(track, start_lba, end_lba);
            if (err != ESP_OK) {
                break;
            }
        }
    }
    free(toc);
    s_audio_production_done = true;
    if (!s_audio_stream_started &&
        uxQueueMessagesWaiting(s_audio_ready_queue) > 0) {
        s_audio_stream_started = true;
        xTaskNotifyGive(s_audio_task);
    }
    if (err == ESP_OK && audio_tracks == 0) {
        ESP_LOGW(TAG, "disc contains no CD-DA audio tracks");
        return ESP_ERR_NOT_FOUND;
    }
    return err;
}

static bool inspect_device(usb_device_handle_t device)
{
    const usb_device_desc_t *dev_desc = NULL;
    const usb_config_desc_t *cfg_desc = NULL;

    if (usb_host_get_device_descriptor(device, &dev_desc) == ESP_OK) {
        ESP_LOGI(TAG, "device %04x:%04x class=%02x",
                 dev_desc->idVendor, dev_desc->idProduct,
                 dev_desc->bDeviceClass);
    }
    if (usb_host_get_active_config_descriptor(device, &cfg_desc) != ESP_OK) {
        return false;
    }

    const uint8_t *p = (const uint8_t *)cfg_desc;
    const uint8_t *end = p + cfg_desc->wTotalLength;
    bool found_mass_storage = false;
    bool in_mass_storage = false;
    while (p + 2 <= end && p[0] >= 2 && p + p[0] <= end) {
        if (p[1] == USB_B_DESCRIPTOR_TYPE_INTERFACE &&
            p[0] >= sizeof(usb_intf_desc_t)) {
            const usb_intf_desc_t *intf = (const usb_intf_desc_t *)p;
            ESP_LOGI(TAG, "interface=%u class=%02x subclass=%02x protocol=%02x",
                     intf->bInterfaceNumber, intf->bInterfaceClass,
                     intf->bInterfaceSubClass, intf->bInterfaceProtocol);
            if (intf->bInterfaceClass == USB_CLASS_MASS_STORAGE) {
                found_mass_storage = true;
                in_mass_storage = true;
                s_msc_interface = intf->bInterfaceNumber;
                ESP_LOGI(TAG, "mass-storage candidate found; CD-ROM SCSI layer is next");
            } else {
                in_mass_storage = false;
            }
        } else if (p[1] == USB_B_DESCRIPTOR_TYPE_ENDPOINT &&
                   p[0] >= sizeof(usb_ep_desc_t) && in_mass_storage) {
            const usb_ep_desc_t *ep = (const usb_ep_desc_t *)p;
            if ((ep->bmAttributes & 0x03) == USB_BM_ATTRIBUTES_XFER_BULK) {
                if (ep->bEndpointAddress & USB_B_ENDPOINT_ADDRESS_EP_DIR_MASK) {
                    s_bulk_in = ep->bEndpointAddress;
                    s_bulk_in_mps = ep->wMaxPacketSize & 0x07ff;
                } else {
                    s_bulk_out = ep->bEndpointAddress;
                }
            }
        }
        p += p[0];
    }
    if (!found_mass_storage) {
        ESP_LOGW(TAG, "device has no USB mass-storage interface");
    }
    return found_mass_storage && s_bulk_in && s_bulk_out;
}

static void client_event_callback(const usb_host_client_event_msg_t *msg,
                                  void *arg)
{
    (void)arg;
    if (msg->event == USB_HOST_CLIENT_EVENT_NEW_DEV && !s_device) {
        s_new_device_address = msg->new_dev.address;
    } else if (msg->event == USB_HOST_CLIENT_EVENT_DEV_GONE &&
               msg->dev_gone.dev_hdl == s_device) {
        s_device_gone = true;
    }
}

static void host_library_task(void *arg)
{
    const usb_host_config_t config = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
    };
    TaskHandle_t caller = (TaskHandle_t)arg;
    ESP_ERROR_CHECK(usb_host_install(&config));
    xTaskNotifyGive(caller);

    while (true) {
        uint32_t flags = 0;
        ESP_ERROR_CHECK(usb_host_lib_handle_events(portMAX_DELAY, &flags));
    }
}

static void host_client_task(void *arg)
{
    (void)arg;
    const usb_host_client_config_t config = {
        .is_synchronous = false,
        .max_num_event_msg = 8,
        .async = {
            .client_event_callback = client_event_callback,
            .callback_arg = NULL,
        },
    };
    ESP_ERROR_CHECK(usb_host_client_register(&config, &s_client));

    while (true) {
        ESP_ERROR_CHECK(usb_host_client_handle_events(s_client, portMAX_DELAY));
        if (s_device_gone && s_device) {
            s_device_gone = false;
            ESP_LOGW(TAG, "USB device disconnected");
            if (s_bulk_in && s_bulk_out) {
                usb_host_interface_release(s_client, s_device, s_msc_interface);
            }
            ESP_ERROR_CHECK(usb_host_device_close(s_client, s_device));
            s_device = NULL;
            s_bulk_in = 0;
            s_bulk_out = 0;
        }
        if (s_new_device_address && !s_device) {
            uint8_t address = s_new_device_address;
            s_new_device_address = 0;
            esp_err_t err = usb_host_device_open(s_client, address, &s_device);
            if (err == ESP_OK) {
                ESP_LOGI(TAG, "USB device connected at address %u", address);
                if (inspect_device(s_device)) {
                    err = probe_scsi_cdrom();
                    if (err == ESP_OK) {
                        err = play_disc();
                    }
                    if (err != ESP_OK && !s_device_gone) {
                        ESP_LOGE(TAG, "CD operation failed: %s",
                                 esp_err_to_name(err));
                    }
                }
            } else {
                ESP_LOGE(TAG, "cannot open device %u: %s", address,
                         esp_err_to_name(err));
            }
        }
    }
}

esp_err_t usb_host_service_start(void)
{
    if (s_client_task) {
        return ESP_ERR_INVALID_STATE;
    }
    BaseType_t ok = xTaskCreatePinnedToCore(host_library_task, "usb_events",
                                            4096, xTaskGetCurrentTaskHandle(),
                                            2, NULL, 0);
    if (ok != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2000)) == 0) {
        return ESP_ERR_TIMEOUT;
    }
    ok = xTaskCreatePinnedToCore(host_client_task, "usb_cd_client", 4096,
                                 NULL, 3, &s_client_task, 0);
    if (ok != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "USB Host ready on the ESP32-S3 native USB port");
    return ESP_OK;
}
