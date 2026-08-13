#include "audio_i2s.h"
#include "usb_host_service.h"
#include "esp_log.h"

static const char *TAG = "cdplayer";

void app_main(void)
{
    ESP_LOGI(TAG, "L042 CD player starting");
    ESP_ERROR_CHECK(audio_i2s_init());
    audio_i2s_set_volume(10);
    ESP_ERROR_CHECK(usb_host_service_start());
    ESP_LOGI(TAG, "base services ready; connect a USB optical drive");
}
