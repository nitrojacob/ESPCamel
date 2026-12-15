#include "camera.hpp"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_camera.h"
#include "esp_log.h"
#include "logger.hpp"
#include "rtsp_server.hpp"
#include "jpeg_frame.hpp"
#include <memory>
#include <string>

#include "sdkconfig.h"
#include "cam_board.hpp"
#include "stats.hpp"
#if CONFIG_CAMERA_DUMMY_TEST_FRAME
#include "esp_heap_caps.h"
#include "dummy_frame.hpp"
#include <cstring>
#endif

static const char *TAG = "rover:camera";

#if ESP_CAMERA_SUPPORTED && !CONFIG_CAMERA_DUMMY_TEST_FRAME
static camera_config_t camera_config = {
    .pin_pwdn = CAM_PIN_PWDN,
    .pin_reset = CAM_PIN_RESET,
    .pin_xclk = CAM_PIN_XCLK,
    .pin_sccb_sda = CAM_PIN_SIOD,
    .pin_sccb_scl = CAM_PIN_SIOC,

    .pin_d7 = CAM_PIN_D7,
    .pin_d6 = CAM_PIN_D6,
    .pin_d5 = CAM_PIN_D5,
    .pin_d4 = CAM_PIN_D4,
    .pin_d3 = CAM_PIN_D3,
    .pin_d2 = CAM_PIN_D2,
    .pin_d1 = CAM_PIN_D1,
    .pin_d0 = CAM_PIN_D0,
    .pin_vsync = CAM_PIN_VSYNC,
    .pin_href = CAM_PIN_HREF,
    .pin_pclk = CAM_PIN_PCLK,

    //XCLK 20MHz or 10MHz for OV2640 double FPS (Experimental)
    .xclk_freq_hz = 10000000,
    .ledc_timer = LEDC_TIMER_0,
    .ledc_channel = LEDC_CHANNEL_0,

    //.pixel_format = PIXFORMAT_RGB565, //YUV422,GRAYSCALE,RGB565,JPEG
    .pixel_format = PIXFORMAT_JPEG,
    .frame_size = FRAMESIZE_QVGA,    //QQVGA-UXGA, For ESP32, do not use sizes above QVGA when not JPEG. The performance of the ESP32-S series has improved a lot, but JPEG mode always gives better frame rates.

    .jpeg_quality = 22, //0-63, for OV series camera sensors, lower number means higher quality
    .fb_count = 2,       //2 PSRAM buffers with CAMERA_GRAB_LATEST keeps only the freshest frame queued.
    .fb_location = CAMERA_FB_IN_PSRAM,
    .grab_mode = CAMERA_GRAB_LATEST,
};

static esp_err_t init_camera_hw(void)
{
    esp_err_t err = esp_camera_init(&camera_config);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Camera Init Failed");
        return err;
    }
    sensor_t *s = esp_camera_sensor_get();
    if (s == nullptr) {
        ESP_LOGW(TAG, "Could not get camera sensor handle");
    } else {
        err = s->set_saturation(s, 2);     // -2 to 2
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Setting Camera Saturation Failed");
        }
        s->set_gainceiling(s, GAINCEILING_32X);
        s->set_gain_ctrl(s, 1);
    }

    return ESP_OK;
}
#endif

// Camera task (pinned to Core 1): initializes camera hardware, starts RTSP server, and streams frames.
static void camera_task(void *arg) {
    espp::Logger logger({.tag = TAG, .level = espp::Logger::Verbosity::INFO});
    std::unique_ptr<std::string> ip_cfg(static_cast<std::string *>(arg));
    std::string ip_address = ip_cfg ? *ip_cfg : std::string();
    ip_cfg.reset();

#if CONFIG_CAMERA_DUMMY_TEST_FRAME
    logger.warn("Camera A/B isolation test active: skipping esp_camera_init()");
#elif ESP_CAMERA_SUPPORTED
    if (init_camera_hw() != ESP_OK) {
        vTaskDelete(nullptr);
        return;
    }
    logger.info("Camera initialized on Core {}", xPortGetCoreID());
#else
    logger.error("Camera not supported on this target");
    vTaskDelete(nullptr);
    return;
#endif

    // start RTSP server
    const int server_port = CONFIG_RTSP_SERVER_PORT;
    const std::string server_uri = fmt::format("rtsp://{}:{}/mjpeg/1", ip_address, server_port);
    logger.info("Starting RTSP Server on port {}", server_port);
    logger.info("RTSP URI: {}", server_uri);

    espp::RtspServer rtsp_server({
            .server_address = ip_address,
            .port = server_port,
            .path = "/mjpeg/1",
            .log_level = espp::Logger::Verbosity::WARN,
    });
    rtsp_server.start();

#if CONFIG_CAMERA_DUMMY_TEST_FRAME
    void *raw_dummy = heap_caps_malloc(sizeof(kDummyJpeg), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    const uint8_t *dummy_ptr = kDummyJpeg;
    if (raw_dummy) {
        std::memcpy(raw_dummy, kDummyJpeg, sizeof(kDummyJpeg));
        dummy_ptr = static_cast<const uint8_t *>(raw_dummy);
        logger.info("Dummy JPEG copied to internal RAM ({} B)", sizeof(kDummyJpeg));
    } else {
        logger.warn("Internal RAM alloc failed; using dummy JPEG from flash");
    }
    std::span<const uint8_t> dummy_span(dummy_ptr, sizeof(kDummyJpeg));
    {
        espp::JpegFrame jpeg_frame(dummy_span);
        logger.info("Dummy JPEG frame: {} B, {}x{}", jpeg_frame.get_data().size(),
                    jpeg_frame.get_width(), jpeg_frame.get_height());
        rtsp_server.send_frame(jpeg_frame);
    }
#else
    // send one initial frame to ensure pipeline works
    camera_fb_t *init_pic = esp_camera_fb_get();
    if (init_pic) {
        std::span<const uint8_t> frame_data(reinterpret_cast<const uint8_t *>(init_pic->buf),
                                            init_pic->len);
        espp::JpegFrame jpeg_frame(frame_data);
        logger.info("Parsed JPEG image, num bytes: {}", jpeg_frame.get_data().size());
        logger.info("Created frame of size {}x{}", jpeg_frame.get_width(), jpeg_frame.get_height());
        rtsp_server.send_frame(jpeg_frame);
        esp_camera_fb_return(init_pic);
    } else {
        logger.warn("Failed to get initial camera frame");
    }
#endif

    // main streaming loop
    for (;;) {
        if (!rtsp_server.has_active_sessions()) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        auto cooldown = rtsp_server.get_capture_cooldown();
        if (cooldown.count() > 0) {
            auto backoff_ms = cooldown.count();
            stats::record_frame_drop(static_cast<uint32_t>(backoff_ms));
            logger.warn("RTSP cooldown {} ms (backing off {} ms)", cooldown.count(), backoff_ms);
            vTaskDelay(pdMS_TO_TICKS(backoff_ms));
            continue;
        }
#if CONFIG_CAMERA_DUMMY_TEST_FRAME
        rtsp_server.send_frame(dummy_span);
        stats::record_frame_sent();
#else
        camera_fb_t *pic = esp_camera_fb_get();
        if (!pic) {
            logger.warn("esp_camera_fb_get returned null");
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        std::span<const uint8_t> frame_data(reinterpret_cast<const uint8_t *>(pic->buf), pic->len);
        rtsp_server.send_frame(frame_data);
        stats::record_frame_sent();
        esp_camera_fb_return(pic);
#endif
        constexpr int kBaseCapturePeriodMs = 100;
        auto recommended_ms = (static_cast<int>(rtsp_server.get_recommended_capture_period().count()));
        auto period_ms = (recommended_ms > kBaseCapturePeriodMs) ? recommended_ms
                                                                 : kBaseCapturePeriodMs;
        vTaskDelay(pdMS_TO_TICKS(period_ms));
    }

    vTaskDelete(nullptr);
}

void camera_init(const std::string &ip) {
    auto *ip_cfg = new std::string(ip);
    constexpr uint32_t kCameraTaskStackSize = 8192;
    BaseType_t res = xTaskCreatePinnedToCore(
        camera_task,
        "camera",
        kCameraTaskStackSize,
        ip_cfg,
        tskIDLE_PRIORITY + CONFIG_CAMERA_TASK_PRIORITY_OFFSET,
        nullptr,
        1); // pin to core 1
    if (res != pdPASS) {
        espp::Logger logger({.tag = TAG, .level = espp::Logger::Verbosity::ERROR});
        logger.error("Failed to create camera task (xTaskCreatePinnedToCore returned {} )", (int)res);
        delete ip_cfg;
    }
}