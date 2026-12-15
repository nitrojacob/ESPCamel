#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_camera.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "logger.hpp"
#include "rtsp_server.hpp"
#include "jpeg_frame.hpp"
#include <string>

#include "sdkconfig.h"
#include "cam_board.hpp"
#if CONFIG_CAMERA_DUMMY_TEST_FRAME
#include "dummy_frame.hpp"
#include <cstring>
#endif

static const char *TAG = "rover:camera";

#if ESP_CAMERA_SUPPORTED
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
    .xclk_freq_hz = 20000000,
    .ledc_timer = LEDC_TIMER_0,
    .ledc_channel = LEDC_CHANNEL_0,

    //.pixel_format = PIXFORMAT_RGB565, //YUV422,GRAYSCALE,RGB565,JPEG
    .pixel_format = PIXFORMAT_JPEG,
    .frame_size = FRAMESIZE_QVGA,    //QQVGA-UXGA, For ESP32, do not use sizes above QVGA when not JPEG. The performance of the ESP32-S series has improved a lot, but JPEG mode always gives better frame rates.

    .jpeg_quality = 22, //0-63, for OV series camera sensors, lower number means higher quality
    .fb_count = 1,       //When jpeg mode is used, if fb_count more than one, the driver will work in continuous mode.
    .fb_location = CAMERA_FB_IN_PSRAM,
    .grab_mode = CAMERA_GRAB_WHEN_EMPTY,
};

static esp_err_t init_camera_impl(void)
{
    //initialize the camera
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
        if(err != ESP_OK)
        {
            ESP_LOGE(TAG, "Setting Camera Saturation Failed");
        }
        s->set_gainceiling(s, GAINCEILING_32X);
        s->set_gain_ctrl(s, 1);
    }

    return ESP_OK;
}

struct CameraInitCtx {
    TaskHandle_t waiter;
    esp_err_t result;
};

static void camera_init_task(void *arg) {
    auto *ctx = static_cast<CameraInitCtx *>(arg);
    ctx->result = init_camera_impl();
    xTaskNotifyGive(ctx->waiter);
    vTaskDelete(nullptr);
}

esp_err_t init_camera(void)
{
    if (xPortGetCoreID() == 1) {
        return init_camera_impl();
    }
    CameraInitCtx ctx{.waiter = xTaskGetCurrentTaskHandle(), .result = ESP_FAIL};
    BaseType_t res = xTaskCreatePinnedToCore(
        camera_init_task,
        "cam_init",
        4096,
        &ctx,
        tskIDLE_PRIORITY + 2,
        nullptr,
        1);
    if (res != pdPASS) {
        ESP_LOGE(TAG, "Failed to create Core 1 camera init task");
        return ESP_FAIL;
    }
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    return ctx.result;
}
#endif

static bool raise_task_priority(const char *task_name, UBaseType_t target_priority,
                                espp::Logger &logger) {
    TaskHandle_t handle = xTaskGetHandle(task_name);
    if (!handle) {
        return false;
    }
    UBaseType_t current = uxTaskPriorityGet(handle);
    if (current < target_priority) {
        vTaskPrioritySet(handle, target_priority);
        logger.info("Raised task '{}' priority from {} to {}", task_name,
                    static_cast<unsigned>(current), static_cast<unsigned>(target_priority));
    }
    return true;
}

// Camera task: starts RTSP server and sends frames in a loop.
static void camera_task(void *arg) {
    espp::Logger logger({.tag = TAG, .level = espp::Logger::Verbosity::INFO});

    // arg is expected to be a pointer to a std::pair<std::string,int> allocated by starter
    std::pair<std::string,int> *cfg = reinterpret_cast<std::pair<std::string,int> *>(arg);
    std::string ip_address = cfg ? cfg->first : std::string();
    int server_port = cfg ? cfg->second : 0;
    if (cfg) delete cfg; // free starter-allocated config

    // start RTSP server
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
    constexpr UBaseType_t kRtspTaskPriority = tskIDLE_PRIORITY + 4;
    raise_task_priority("RTSP Accept Tas", kRtspTaskPriority, logger);
    bool session_task_prio_set = false;

    logger.info("Heap free: internal={} B (largest={} B), psram={} B",
                heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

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
    size_t last_frame_bytes = sizeof(kDummyJpeg);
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
    size_t last_frame_bytes = 0;
#endif

    // main streaming loop
    for (;;) {
        if (!session_task_prio_set) {
            session_task_prio_set =
                raise_task_priority("RtspSessionTask", kRtspTaskPriority, logger);
        }
        if (!rtsp_server.has_active_sessions()) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        auto cooldown = rtsp_server.get_capture_cooldown();
        if (cooldown.count() > 0) {
            logger.warn("RTSP cooldown {} ms (last_frame={} B, internal={} B, largest={} B)",
                        cooldown.count(),
                        last_frame_bytes,
                        heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
            vTaskDelay(pdMS_TO_TICKS(cooldown.count()));
            continue;
        }
#if CONFIG_CAMERA_DUMMY_TEST_FRAME
        rtsp_server.send_frame(dummy_span);
#else
        camera_fb_t *pic = esp_camera_fb_get();
        if (!pic) {
            logger.warn("esp_camera_fb_get returned null");
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        last_frame_bytes = pic->len;
        std::span<const uint8_t> frame_data(reinterpret_cast<const uint8_t *>(pic->buf), pic->len);
        rtsp_server.send_frame(frame_data);
        esp_camera_fb_return(pic);
#endif
        auto period_ms = std::max<int>(
            100, static_cast<int>(rtsp_server.get_recommended_capture_period().count()));
        vTaskDelay(pdMS_TO_TICKS(period_ms));
    }

    vTaskDelete(nullptr);
}

void start_camera_task(UBaseType_t priority, uint32_t stack_size, const std::string &ip, int port) {
    // allocate cfg on heap and pass to task; task will free it when starting if needed
    auto *cfg = new std::pair<std::string,int>(ip, port);
    BaseType_t res = xTaskCreatePinnedToCore(
        camera_task,
        "camera",
        stack_size,
        cfg,
        priority,
        nullptr,
        1); // pin to core 1
    if (res != pdPASS) {
        espp::Logger logger({.tag = TAG, .level = espp::Logger::Verbosity::ERROR});
        logger.error("Failed to create camera task (xTaskCreatePinnedToCore returned {} )", (int)res);
        delete cfg;
    }
}