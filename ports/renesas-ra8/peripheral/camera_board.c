#include "camera_board.h"
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "FreeRTOS.h"
#include "hal_data.h"
#include "portable.h"
#include "task.h"
#include "semphr.h"
#include "r_gpt.h"
#include "r_gpt_cfg.h"
#include "camera/ov5640.h"
#include "camera/ov7725.h"
#include "lcd_board.h"

#ifndef CAMERA_STARTUP_TRACE
#define CAMERA_STARTUP_TRACE 0
#endif
#define CAMERA_STARTUP_PRINT(...) do { if (CAMERA_STARTUP_TRACE) printf(__VA_ARGS__); } while (0)

#if !GPT_CFG_OUTPUT_SUPPORT_ENABLE
#error "OV5640 DVP XCLK requires GPT pin output support (r_gpt_cfg.h)"
#endif

typedef struct {
    Camera camera;
    i2c_t *owned_bus;
    void *frame_allocation;
    bool initialized;
    bool capture_ready;
    float configured_fps;
    uint32_t generation;
} CameraBoardState;

static CameraBoardState s_dvp_camera;
static CameraBoardState s_mipi_camera;
static volatile bool s_dual_owned;
static bool s_dual_running;
static TickType_t s_dual_started_at;
static bool s_dual_xclk_open;
/* OV7725 dual capture: only the worker rearms CEU. The mutex protects
 * the last completed buffer against reuse while a caller copies it. */
static volatile bool s_dual_dvp_worker_active;
static volatile bool s_dual_dvp_stop;
static volatile uint32_t s_dual_dvp_error;
static SemaphoreHandle_t s_dual_dvp_lock;
static StaticSemaphore_t s_dual_dvp_lock_storage;
static uint8_t *s_dual_dvp_latest;
static volatile bool s_mipi_only_owned;
static bool s_mipi_only_running;
static CameraBoardSettings s_dvp_settings = {640U, 480U, 0U, 0U};
/* Use the sensor initialization-table clock by default. The legacy C test
 * requests 60 FPS, but this is not guaranteed to be attainable at 1024x600
 * with the current MIPI PLL and lane-rate constraints. Users can explicitly
 * request a supported rate through Camera.configure(fps=...). */
/* Board-verified orientation: apply mirror=False before starting capture. */
static CameraBoardSettings s_mipi_settings = {1024U, 600U, 0U, 1U};

/* Optional HDMI display of captured dual-camera frames. These are CPU-owned
 * copies; VIN/CEU DMA never writes to either staging buffer. */
#define CAMERA_DUAL_VIEW_FRAME_BYTES (1024U * 600U * 2U)
#define CAMERA_DUAL_VIEW_SCALE_BYTES (640U * 480U * 2U)
#define CAMERA_DUAL_VIEW_ALIGN 64U
static void *s_dual_view_allocation;
static uint8_t *s_dual_view_frame;
static uint8_t *s_dual_view_scaled;
static LCD_DeviceType *s_dual_lcd;
/* Clear the background only when the displayed layout changes. */
static int s_dual_view_layout = -1;
static unsigned s_dual_both_drawn;
static unsigned s_mipi_preview_step = 1U;
static uint32_t s_mipi_show_count;
static volatile bool s_mipi_packed_display;
static volatile bool s_dual_zero_active;
static volatile uint32_t s_dual_zero_dvp_count;
static volatile uint32_t s_dual_zero_pace_ms;
static display_frame_layer_t s_mipi_zero_layer = DISPLAY_FRAME_LAYER_1;
static size_t s_mipi_zero_offset;
static volatile uint32_t s_mipi_zero_submitted;
static volatile uint32_t s_mipi_zero_error;
static volatile uint32_t s_mipi_zero_bad_slot;
static volatile uint32_t s_mipi_zero_bad_count;
static uint32_t s_mipi_zero_last_count;
static uint8_t s_mipi_zero_last_slot;

#define CAMERA_DUAL_DVP_ADDRESS 0x3DU
#define CAMERA_DUAL_DVP_FRAME_ALIGN 128U
#define CAMERA_DUAL_DVP_FRAME_BYTES ((size_t)s_dvp_settings.width * s_dvp_settings.height * 2U)
#define CAMERA_DUAL_DVP_FRAME_COUNT 3U

#if CAMERA_EN_MIPI
#define CAMERA_MIPI_FRAME_ALIGN 128U
#define CAMERA_MIPI_FRAME_BYTES ((size_t)s_mipi_settings.width * s_mipi_settings.height * 2U)
#define CAMERA_MIPI_FRAME_COUNT 3U

static capture_cfg_t s_mipi_capture_cfg;
static vin_extended_cfg_t s_mipi_vin_cfg;
static capture_instance_t s_mipi_instance;
#endif

static CameraBoardState *cameraBoardState(CameraInterfaceEnum interface)
{
    if (interface == CAMERA_INTERFACE_DVP) {
        return &s_dvp_camera;
    }
    if (interface == CAMERA_INTERFACE_MIPI_CSI) {
        return &s_mipi_camera;
    }
    return NULL;
}

uint32_t Camera_BoardInitializeWithConfig(const CameraConfig *config, Camera **camera)
{
    if (camera == NULL) {
        return FSP_ERR_INVALID_POINTER;
    }
    *camera = NULL;
    if (config == NULL || config->i2c == NULL || config->i2c->instance == NULL ||
        config->peripheral_inst == NULL) {
        return FSP_ERR_INVALID_POINTER;
    }
    CameraBoardState *state = cameraBoardState(config->interface);
    if (state == NULL || config->length == 0U || config->width == 0U ||
        (config->model != CAMERA_MODEL_OV5640 && config->model != CAMERA_MODEL_OV7725)) {
        return FSP_ERR_INVALID_ARGUMENT;
    }
    if (config->interface == CAMERA_INTERFACE_MIPI_CSI &&
        config->model != CAMERA_MODEL_OV5640) {
        return FSP_ERR_UNSUPPORTED;
    }
#if !CAMERA_EN_DVP
    if (config->interface == CAMERA_INTERFACE_DVP) {
        return FSP_ERR_UNSUPPORTED;
    }
#endif
#if !CAMERA_EN_MIPI
    if (config->interface == CAMERA_INTERFACE_MIPI_CSI) {
        return FSP_ERR_UNSUPPORTED;
    }
#endif
    if (state->initialized || state->owned_bus != NULL) {
        return FSP_ERR_IN_USE;
    }
    CameraBoardState *other = state == &s_dvp_camera ? &s_mipi_camera : &s_dvp_camera;
    /* Initialization starts at the default SCCB address. Sharing a bus is
     * allowed only after the other OV5640 has been moved to another address. */
    if (other->initialized && config->model == CAMERA_MODEL_OV5640 &&
        other->camera.model == CAMERA_MODEL_OV5640 &&
        other->camera.i2c_address == OV5640_IIC_ADDR &&
        config->i2c->instance->p_ctrl == other->camera.i2c->instance->p_ctrl) {
        return FSP_ERR_IN_USE;
    }

    uint32_t err = CameraInit(&state->camera, config);
    if (err != FSP_SUCCESS) {
        return err;
    }
    state->initialized = true;
    *camera = &state->camera;
    return FSP_SUCCESS;
}

uint32_t Camera_BoardInitialize(CameraModelEnum model, Camera **camera)
{
    if (camera == NULL || (model != CAMERA_MODEL_OV5640 && model != CAMERA_MODEL_OV7725)) {
        return FSP_ERR_INVALID_ARGUMENT;
    }
    *camera = NULL;
    if (s_dvp_camera.initialized) {
        /* Only reuse the legacy board-owned configuration here. */
        if (s_dvp_camera.camera.model != model || s_dvp_camera.owned_bus == NULL) {
            return FSP_ERR_IN_USE;
        }
        *camera = &s_dvp_camera.camera;
        return FSP_SUCCESS;
    }
    if (s_dvp_camera.owned_bus != NULL) {
        return FSP_ERR_IN_USE;
    }
    i2c_t *bus = NULL;
    uint32_t err = IIC_BoardAcquire(&bus);
    if (err != FSP_SUCCESS) {
        return err;
    }
    CameraConfig config = {
        .i2c = bus,
        .model = model,
        .interface = CAMERA_INTERFACE_DVP,
        .length = s_dvp_settings.width,
        .width = s_dvp_settings.height,
        .peripheral_inst = model == CAMERA_MODEL_OV5640
            ? (const void *)&g_ceu_ov5640 : (const void *)&g_ceu_ov7725,
    };
    err = Camera_BoardInitializeWithConfig(&config, camera);
    /* Keep ownership if release fails so Deinitialize can retry. */
    if (err == FSP_SUCCESS || IIC_BoardRelease(bus) != FSP_SUCCESS) {
        s_dvp_camera.owned_bus = bus;
    }
    return err;
}

uint32_t Camera_BoardInitializeMIPI(Camera **camera)
{
    if (camera == NULL) {
        return FSP_ERR_INVALID_POINTER;
    }
    *camera = NULL;
#if CAMERA_EN_MIPI
    if (s_mipi_camera.initialized) {
        if (s_mipi_camera.frame_allocation == NULL) {
            return FSP_ERR_IN_USE;
        }
        *camera = &s_mipi_camera.camera;
        return FSP_SUCCESS;
    }
    if (s_mipi_camera.owned_bus != NULL || s_mipi_camera.frame_allocation != NULL ||
        g_mipi_phy_st7796u.p_ctrl->open != 0U) {
        return FSP_ERR_IN_USE;
    }
    const vin_extended_cfg_t *vin_cfg = g_vin_ov5640_cfg.p_extend;
    if (vin_cfg->input_ctrl.cfg_bits.scaling_enable) {
        return FSP_ERR_INVALID_ARGUMENT;
    }
    i2c_t *bus = NULL;
    uint32_t err = IIC_BoardAcquire(&bus);
    if (err != FSP_SUCCESS) {
        return err;
    }
    /* Match the selected runtime VIN dimensions. One allocation keeps
     * all three 128-byte-aligned frames in the uncached FreeRTOS SDRAM heap. */
    const size_t bytes = CAMERA_MIPI_FRAME_BYTES * CAMERA_MIPI_FRAME_COUNT;
    void *allocation = pvPortMalloc(bytes + CAMERA_MIPI_FRAME_ALIGN - 1U);
    if (allocation == NULL) {
        err = FSP_ERR_OUT_OF_MEMORY;
        goto release_bus;
    }
    uintptr_t aligned = ((uintptr_t)allocation + CAMERA_MIPI_FRAME_ALIGN - 1U)
        & ~((uintptr_t)CAMERA_MIPI_FRAME_ALIGN - 1U);
    if (aligned < 0x68000000UL || aligned > 0x6A000000UL - bytes) {
        err = FSP_ERR_INVALID_ADDRESS;
        goto release_buffer;
    }
    s_mipi_vin_cfg = *vin_cfg;
    s_mipi_vin_cfg.input_ctrl.image_stride = s_mipi_settings.width;
    s_mipi_vin_cfg.input_ctrl.preclip.pixel_start = 0U;
    s_mipi_vin_cfg.input_ctrl.preclip.pixel_end = s_mipi_settings.width - 1U;
    s_mipi_vin_cfg.input_ctrl.preclip.line_start = 0U;
    s_mipi_vin_cfg.input_ctrl.preclip.line_end = s_mipi_settings.height - 1U;
    CAMERA_STARTUP_PRINT("CAMERA_MIPI: VIN runtime size=%ux%u stride=%u frame_bytes=%lu\r\n",
           (unsigned)s_mipi_settings.width, (unsigned)s_mipi_settings.height,
           (unsigned)s_mipi_vin_cfg.input_ctrl.image_stride,
           (unsigned long)CAMERA_MIPI_FRAME_BYTES);
    for (uint32_t i = 0; i < CAMERA_MIPI_FRAME_COUNT; i++) {
        s_mipi_vin_cfg.output_ctrl.image_buffer[i] =
            (uint8_t *)aligned + i * CAMERA_MIPI_FRAME_BYTES;
    }
    s_mipi_vin_cfg.output_ctrl.use_runtime_buffer = false;
    s_mipi_capture_cfg = g_vin_ov5640_cfg;
    s_mipi_capture_cfg.p_extend = &s_mipi_vin_cfg;
    s_mipi_instance = g_vin_ov5640;
    s_mipi_instance.p_cfg = &s_mipi_capture_cfg;
    CameraConfig config = {
        .i2c = bus,
        .model = CAMERA_MODEL_OV5640,
        .interface = CAMERA_INTERFACE_MIPI_CSI,
        .length = s_mipi_settings.width,
        .width = s_mipi_settings.height,
        .peripheral_inst = &s_mipi_instance,
    };
    err = Camera_BoardInitializeWithConfig(&config, camera);
    if (err == FSP_SUCCESS) {
        s_mipi_camera.owned_bus = bus;
        s_mipi_camera.frame_allocation = allocation;
        return FSP_SUCCESS;
    }
release_buffer:
    vPortFree(allocation);
release_bus:
    if (IIC_BoardRelease(bus) != FSP_SUCCESS) {
        s_mipi_camera.owned_bus = bus;
    }
    return err;
#else
    return FSP_ERR_UNSUPPORTED;
#endif
}

uint32_t Camera_BoardDeinitializeInterface(CameraInterfaceEnum interface)
{
    CameraBoardState *state = cameraBoardState(interface);
    if (state == NULL) {
        return FSP_ERR_INVALID_ARGUMENT;
    }
    if (state->initialized) {
        state->capture_ready = false;
        /* Close CEU/VIN even if a single-frame callback cleared capture_start. */
        uint32_t err = CameraStopCapture(&state->camera);
        if (err != FSP_SUCCESS && err != FSP_ERR_NOT_OPEN) {
            return err;
        }
        state->initialized = false;
        state->camera.image = NULL;
        state->camera.image_ready = NULL;
    }
    if (s_dual_owned || s_mipi_only_owned) {
        /* Keep a closed module off the shared SCCB bus. Init will release
         * its reset only after the other module has been isolated/remapped. */
        uint32_t err = OV5640_HoldReset(interface);
        if (err != FSP_SUCCESS) {
            return err;
        }
    }
    if (state->frame_allocation != NULL) {
        vPortFree(state->frame_allocation);
        state->frame_allocation = NULL;
    }
    if (state->owned_bus != NULL) {
        uint32_t err = IIC_BoardRelease(state->owned_bus);
        if (err != FSP_SUCCESS) {
            return err;
        }
        state->owned_bus = NULL;
    }
    return FSP_SUCCESS;
}

uint32_t Camera_BoardDeinitialize(void)
{
    return Camera_BoardDeinitializeInterface(CAMERA_INTERFACE_DVP);
}

/* OV5640 FreeRTOS preview task and HDMI pipeline. */
/* 640x480 RGB565 DVP frames; CEU DMA requires an uncached SDRAM buffer. */
#define CAMERA_PREVIEW_FRAME_ALIGN         64U
#define CAMERA_PREVIEW_FRAME_BYTES         ((size_t)s_dvp_settings.width * s_dvp_settings.height * 2U)
#define CAMERA_PREVIEW_FRAME_TIMEOUT_MS    3000U
#define CAMERA_PREVIEW_LCD_WAIT_MS         1000U
#define CAMERA_PREVIEW_LOG_INTERVAL_MS     5000U
#ifndef CAMERA_PREVIEW_PERIODIC_LOG
#define CAMERA_PREVIEW_PERIODIC_LOG        0
#endif
#define CAMERA_PREVIEW_STACK_WORDS         4096U
#define CAMERA_PREVIEW_TASK_PRIORITY       (tskIDLE_PRIORITY + 3U)

#define SDRAM_BASE_ADDR                    0x68000000UL
#define SDRAM_END_ADDR                     0x6A000000UL

static void *s_capture_allocation;
static uint8_t *s_capture_a;
static uint8_t *s_capture_b;
static LCD_DeviceType *s_preview_lcd;
static bool s_preview_resources_owned;
static bool s_preview_xclk_open;

static volatile bool s_preview_active;
static volatile bool s_preview_stop_requested;
static volatile uint32_t s_preview_last_error;
static CameraModelEnum s_preview_model = CAMERA_MODEL_OV5640;

typedef enum {
    CAMERA_SNAPSHOT_IDLE,
    CAMERA_SNAPSHOT_PENDING,
    CAMERA_SNAPSHOT_COPYING,
    CAMERA_SNAPSHOT_DONE,
} CameraSnapshotState;

static struct {
    uint8_t *destination;
    CameraSnapshotState state;
    uint32_t result;
} s_preview_snapshot;

/* GPT10 generates OV5640 DVP XCLK on P109 (12 MHz, GPTCLK=240 MHz).
 * The preview task or dual-camera entry owns it, never both. */
static gpt_instance_ctrl_t s_xclk_ctrl;
static const gpt_extended_cfg_t s_xclk_extend = {
    .gtioca = { .output_enabled = true, .stop_level = GPT_PIN_LEVEL_LOW },
    .gtiocb = { .output_enabled = false, .stop_level = GPT_PIN_LEVEL_LOW },
    .capture_a_irq = FSP_INVALID_VECTOR,
    .capture_b_irq = FSP_INVALID_VECTOR,
    .compare_match_c_irq = FSP_INVALID_VECTOR,
    .compare_match_d_irq = FSP_INVALID_VECTOR,
    .compare_match_e_irq = FSP_INVALID_VECTOR,
    .compare_match_f_irq = FSP_INVALID_VECTOR,
};
static const timer_cfg_t s_xclk_cfg = {
    .mode = TIMER_MODE_PERIODIC,
    .period_counts = 20,
    .source_div = TIMER_SOURCE_DIV_1,
    .duty_cycle_counts = 10,
    .channel = 10,
    .cycle_end_irq = FSP_INVALID_VECTOR,
    .p_extend = &s_xclk_extend,
};
static const timer_instance_t s_xclk = {
    .p_ctrl = &s_xclk_ctrl,
    .p_cfg = &s_xclk_cfg,
    .p_api = &g_timer_on_gpt,
};

static bool cameraPreviewHasResources(void)
{
    return s_capture_allocation != NULL || s_preview_lcd != NULL ||
        s_preview_xclk_open || s_dvp_camera.initialized ||
        s_dvp_camera.owned_bus != NULL || s_dvp_camera.frame_allocation != NULL;
}

uint32_t Camera_BoardGetSettings(CameraInterfaceEnum interface, CameraBoardSettings *settings)
{
    if (settings == NULL || cameraBoardState(interface) == NULL) {
        return FSP_ERR_INVALID_ARGUMENT;
    }
    taskENTER_CRITICAL();
    *settings = interface == CAMERA_INTERFACE_DVP ? s_dvp_settings : s_mipi_settings;
    /* Report the active stored frame dimensions for Python snapshots. */
    if (interface == CAMERA_INTERFACE_MIPI_CSI && s_dual_running &&
        s_mipi_camera.initialized) {
        settings->width = s_mipi_camera.camera.length;
        settings->height = s_mipi_camera.camera.width;
    }
    taskEXIT_CRITICAL();
    return FSP_SUCCESS;
}

uint32_t Camera_BoardConfigure(CameraInterfaceEnum interface, const CameraBoardSettings *settings)
{
    if (settings == NULL || cameraBoardState(interface) == NULL || settings->mirror > 2U) {
        return FSP_ERR_INVALID_ARGUMENT;
    }
    if (interface == CAMERA_INTERFACE_DVP) {
        if (!((settings->width == 320U && settings->height == 240U) ||
              (settings->width == 640U && settings->height == 480U))) {
            return FSP_ERR_INVALID_SIZE;
        }
    } else if (!((settings->width == 1024U && settings->height == 600U) ||
                 (settings->width == 640U && settings->height == 480U))) {
        return FSP_ERR_INVALID_SIZE;
    }
    taskENTER_CRITICAL();
    bool busy = s_preview_active || s_dual_owned || s_mipi_only_owned ||
        cameraPreviewHasResources() ||
        s_mipi_camera.initialized || s_mipi_camera.owned_bus != NULL ||
        s_mipi_camera.frame_allocation != NULL ||
        s_preview_snapshot.state != CAMERA_SNAPSHOT_IDLE;
    if (!busy) {
        if (interface == CAMERA_INTERFACE_DVP) {
            s_dvp_settings = *settings;
        } else {
            s_mipi_settings = *settings;
        }
    }
    taskEXIT_CRITICAL();
    return busy ? FSP_ERR_IN_USE : FSP_SUCCESS;
}

/* Called by the session owner after sensor initialization, before capture.
 * CameraInit has already applied dimensions. Never perform SCCB from a query
 * while the preview task can stop or release the shared bus. */
static uint32_t cameraSensorMirror(Camera *camera, bool set, bool enable, uint8_t *readback);

static uint32_t cameraApplyFPS(CameraBoardState *state, const CameraBoardSettings *settings)
{
    state->configured_fps = 0.0f;
    state->generation++;
    if (settings->fps != 0U) {
        uint16_t actual = 0;
        uint32_t err = CameraSetFPS(&state->camera, settings->fps, &actual, false);
        if (err != FSP_SUCCESS) {
            return err;
        }
        state->configured_fps = actual;
    } else if (state->camera.getCalFPS != NULL) {
        uint32_t err = CameraGetCalFPS(&state->camera, &state->configured_fps);
        if (err != FSP_SUCCESS) return err;
    }
    /* Apply orientation only before capture, after any size/clock settings. */
    if (settings->mirror != 0U) {
        uint8_t readback;
        return cameraSensorMirror(&state->camera, true, settings->mirror == 2U, &readback);
    }
    return FSP_SUCCESS;
}

static bool cameraSessionReady(CameraInterfaceEnum interface)
{
    CameraBoardState *state = cameraBoardState(interface);
    return state != NULL && state->initialized && state->capture_ready &&
        (s_dual_running || (interface == CAMERA_INTERFACE_MIPI_CSI &&
         s_mipi_only_running) || (interface == CAMERA_INTERFACE_DVP &&
         s_preview_active && !s_preview_stop_requested));
}

uint32_t Camera_BoardGetConfiguredFPS(CameraInterfaceEnum interface, float *fps)
{
    if (fps == NULL || cameraBoardState(interface) == NULL) {
        return FSP_ERR_INVALID_ARGUMENT;
    }
    taskENTER_CRITICAL();
    bool ready = cameraSessionReady(interface);
    *fps = cameraBoardState(interface)->configured_fps;
    taskEXIT_CRITICAL();
    if (!ready) {
        return FSP_ERR_NOT_OPEN;
    }
    return *fps > 0.0f ? FSP_SUCCESS : FSP_ERR_UNSUPPORTED;
}

uint32_t Camera_BoardMeasureFPS(CameraInterfaceEnum interface, uint32_t interval_ms, float *fps)
{
    CameraBoardState *state = cameraBoardState(interface);
    if (state == NULL || fps == NULL || interval_ms < 100U || interval_ms > 10000U) {
        return FSP_ERR_INVALID_ARGUMENT;
    }
    uint32_t before = 0, after = 0;
    taskENTER_CRITICAL();
    uint32_t generation = state->generation;
    uint32_t err = cameraSessionReady(interface)
        ? CameraGetCaptureCnt(&state->camera, &before) : FSP_ERR_NOT_OPEN;
    TickType_t begin = xTaskGetTickCount();
    taskEXIT_CRITICAL();
    if (err != FSP_SUCCESS) {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(interval_ms));
    taskENTER_CRITICAL();
    err = cameraSessionReady(interface) && state->generation == generation
        ? CameraGetCaptureCnt(&state->camera, &after) : FSP_ERR_NOT_OPEN;
    TickType_t elapsed = xTaskGetTickCount() - begin;
    taskEXIT_CRITICAL();
    if (err == FSP_SUCCESS) {
        *fps = elapsed ? (float)(uint32_t)(after - before) * 1000.0f /
            ((float)elapsed * portTICK_PERIOD_MS) : 0.0f;
    }
    return err;
}

/* Called only by the owning task during shutdown, or after it has exited.
 * Never release DMA buffers while CEU could still be writing them. Retain
 * failed GLCDC/I2C/XCLK cleanup state so a later stop() can retry. */
static uint32_t cameraPreviewCleanupResources(void)
{
    uint32_t err = FSP_SUCCESS;
    if (s_dvp_camera.initialized || s_dvp_camera.owned_bus != NULL) {
        uint32_t cleanup = Camera_BoardDeinitialize();
        if (cleanup != FSP_SUCCESS) {
            err = cleanup;
        }
    }
    if (s_preview_lcd != NULL) {
        uint32_t cleanup = LCD_BoardDeinitialize(s_preview_lcd);
        if (cleanup == FSP_SUCCESS) {
            s_preview_lcd = NULL;
        } else if (err == FSP_SUCCESS) {
            err = cleanup;
        }
    }
    /* XCLK must stay available if CEU close failed. */
    if (s_preview_xclk_open && !s_dvp_camera.initialized) {
        uint32_t cleanup = s_xclk.p_api->stop(s_xclk.p_ctrl);
        if (cleanup == FSP_SUCCESS) {
            cleanup = s_xclk.p_api->close(s_xclk.p_ctrl);
        }
        if (cleanup == FSP_SUCCESS) {
            s_preview_xclk_open = false;
        } else if (err == FSP_SUCCESS) {
            err = cleanup;
        }
    }
    if (!s_dvp_camera.initialized && s_capture_allocation != NULL) {
        s_capture_a = NULL;
        s_capture_b = NULL;
        s_dvp_camera.camera.image_ready = NULL;
        vPortFree(s_capture_allocation);
        s_capture_allocation = NULL;
    }
    return err;
}

static uint32_t previewElapsedMs(TickType_t since)
{
    return (uint32_t)(xTaskGetTickCount() - since) * portTICK_PERIOD_MS;
}

/* Called only by Camera_Task while a completed CEU frame is still stable.
 * The reader owns destination until DONE. Do not hold interrupts disabled
 * across the full VGA memcpy. */
static void cameraPreviewSnapshotCopy(const uint8_t *complete)
{
    taskENTER_CRITICAL();
    bool requested = s_preview_snapshot.state == CAMERA_SNAPSHOT_PENDING;
    if (requested) {
        s_preview_snapshot.state = CAMERA_SNAPSHOT_COPYING;
    }
    taskEXIT_CRITICAL();
    if (!requested) {
        return;
    }

    memcpy(s_preview_snapshot.destination, complete, CAMERA_PREVIEW_FRAME_BYTES);
    taskENTER_CRITICAL();
    s_preview_snapshot.result = FSP_SUCCESS;
    s_preview_snapshot.state = CAMERA_SNAPSHOT_DONE;
    taskEXIT_CRITICAL();
}

/* A timed-out pending request can be cancelled immediately. Once copying
 * begins, the caller must wait for DONE before freeing its destination. */
uint32_t CameraPreview_CopyFrame(uint8_t *buffer, size_t size, uint32_t timeout_ms)
{
    if (buffer == NULL || size < CAMERA_PREVIEW_FRAME_BYTES || timeout_ms == 0U) {
        return FSP_ERR_INVALID_ARGUMENT;
    }
    taskENTER_CRITICAL();
    if (!s_preview_active || s_preview_stop_requested) {
        taskEXIT_CRITICAL();
        return FSP_ERR_NOT_OPEN;
    }
    if (s_preview_snapshot.state != CAMERA_SNAPSHOT_IDLE) {
        taskEXIT_CRITICAL();
        return FSP_ERR_IN_USE;
    }
    s_preview_snapshot.destination = buffer;
    s_preview_snapshot.result = FSP_SUCCESS;
    s_preview_snapshot.state = CAMERA_SNAPSHOT_PENDING;
    taskEXIT_CRITICAL();

    TickType_t begin = xTaskGetTickCount();
    for (;;) {
        bool expired = previewElapsedMs(begin) >= timeout_ms;
        taskENTER_CRITICAL();
        CameraSnapshotState state = s_preview_snapshot.state;
        if (state == CAMERA_SNAPSHOT_DONE) {
            uint32_t result = s_preview_snapshot.result;
            s_preview_snapshot.destination = NULL;
            s_preview_snapshot.state = CAMERA_SNAPSHOT_IDLE;
            taskEXIT_CRITICAL();
            return result;
        }
        if (expired && state == CAMERA_SNAPSHOT_PENDING) {
            s_preview_snapshot.destination = NULL;
            s_preview_snapshot.state = CAMERA_SNAPSHOT_IDLE;
            taskEXIT_CRITICAL();
            return FSP_ERR_TIMEOUT;
        }
        taskEXIT_CRITICAL();
        /* If already COPYING, wait for the memcpy to finish even after the
         * deadline; otherwise the worker could write into freed SDRAM. */
        vTaskDelay(pdMS_TO_TICKS(1U));
    }
}

static uint32_t previewWaitForFrame(Camera *camera)
{
    TickType_t since = xTaskGetTickCount();
    while (!s_preview_stop_requested &&
           previewElapsedMs(since) < CAMERA_PREVIEW_FRAME_TIMEOUT_MS) {
        uint32_t ready = CameraIsCaptureDone(camera);
        if (ready != 0U) {
            return ready;
        }
        vTaskDelay(pdMS_TO_TICKS(1U));
    }
    return FSP_ERR_TIMEOUT;
}

static uint32_t previewWaitForLcd(LCD_DeviceType *lcd)
{
    TickType_t since = xTaskGetTickCount();
    while (!s_preview_stop_requested &&
           previewElapsedMs(since) < CAMERA_PREVIEW_LCD_WAIT_MS) {
        bool idle = false;
        uint32_t err = LCD_IsIdle(lcd, &idle);
        if (err != FSP_SUCCESS) {
            return err;
        }
        if (idle) {
            return FSP_SUCCESS;
        }
        vTaskDelay(pdMS_TO_TICKS(1U));
    }
    return FSP_ERR_TIMEOUT;
}

/* GLCDC can reject a bufferChange near its line-detection/update boundary.
 * LCD_Present maps that timing-specific busy status to FSP_ERR_IN_USE.
 * Retry on a later tick without modifying the source bitmap or dirty rect. */
static uint32_t previewPresentWithRetry(LCD_DeviceType *lcd)
{
    TickType_t since = xTaskGetTickCount();
    uint32_t err = FSP_SUCCESS;
    do {
        err = LCD_Present(lcd);
        if (err != FSP_ERR_IN_USE) {
            return err;
        }
        vTaskDelay(pdMS_TO_TICKS(1U));
    } while (!s_preview_stop_requested &&
             previewElapsedMs(since) < CAMERA_PREVIEW_LCD_WAIT_MS);

    return FSP_ERR_TIMEOUT;
}

static fsp_err_t cameraStartXclk(void)
{
    fsp_err_t err = s_xclk.p_api->open(s_xclk.p_ctrl, s_xclk.p_cfg);
    if (err != FSP_SUCCESS) {
        return err;
    }

    timer_info_t info;
    err = s_xclk.p_api->infoGet(s_xclk.p_ctrl, &info);
    if (err == FSP_SUCCESS &&
        (info.period_counts == 0U ||
         (uint64_t)info.period_counts * OV5640_DVP_XCLK_HZ != info.clock_frequency)) {
        err = FSP_ERR_INVALID_ARGUMENT;
    }
    if (err == FSP_SUCCESS) {
        err = R_IOPORT_PinCfg(&g_ioport_ctrl, BSP_IO_PORT_01_PIN_09,
                              IOPORT_CFG_PERIPHERAL_PIN | IOPORT_PERIPHERAL_GPT1);
    }
    if (err == FSP_SUCCESS) {
        err = s_xclk.p_api->start(s_xclk.p_ctrl);
    }
    if (err == FSP_SUCCESS &&
        (s_xclk_ctrl.p_reg->GTIOR & R_GPT0_GTIOR_OAE_Msk) == 0U) {
        printf("CAMERA: GPT10 GTIOCA output disabled (GTIOR=0x%08lX)\r\n",
               (unsigned long)s_xclk_ctrl.p_reg->GTIOR);
        (void)s_xclk.p_api->stop(s_xclk.p_ctrl);
        err = FSP_ERR_UNSUPPORTED;
    }
    if (err != FSP_SUCCESS) {
        (void)s_xclk.p_api->close(s_xclk.p_ctrl);
        return err;
    }
    CAMERA_STARTUP_PRINT("CAMERA: GPT10 XCLK configured %lu Hz (%lu Hz / %lu counts)\r\n",
           (unsigned long)OV5640_DVP_XCLK_HZ,
           (unsigned long)info.clock_frequency,
           (unsigned long)info.period_counts);
    R_BSP_SoftwareDelay(10, BSP_DELAY_UNITS_MILLISECONDS);
    return FSP_SUCCESS;
}

bool CameraDual_IsActive(void)
{
    return s_dual_owned;
}

/* Create the HDMI resources only on the first explicit show() request.
 * This does not activate MIPI DSI, which shares the camera's CSI PHY. */
static uint32_t cameraDualDisplayPrepare(void)
{
    if (!s_dual_running && !s_mipi_only_running) {
        return FSP_ERR_NOT_OPEN;
    }
    if (s_dual_running && (s_dvp_settings.width != 640U || s_dvp_settings.height != 480U)) {
        return FSP_ERR_UNSUPPORTED;
    }
    if (s_dual_running && s_dual_view_frame == NULL) {
        const size_t bytes = CAMERA_DUAL_VIEW_FRAME_BYTES +
            CAMERA_DUAL_VIEW_SCALE_BYTES;
        void *allocation = pvPortMalloc(bytes + CAMERA_DUAL_VIEW_ALIGN - 1U);
        if (allocation == NULL) {
            return FSP_ERR_OUT_OF_MEMORY;
        }
        uintptr_t aligned = ((uintptr_t)allocation + CAMERA_DUAL_VIEW_ALIGN - 1U)
            & ~((uintptr_t)CAMERA_DUAL_VIEW_ALIGN - 1U);
        if (aligned < SDRAM_BASE_ADDR || aligned > SDRAM_END_ADDR - bytes) {
            vPortFree(allocation);
            return FSP_ERR_INVALID_ADDRESS;
        }
        s_dual_view_allocation = allocation;
        s_dual_view_frame = (uint8_t *)aligned;
        s_dual_view_scaled = s_dual_view_frame + CAMERA_DUAL_VIEW_FRAME_BYTES;
    }
    if (s_dual_lcd == NULL) {
        s_dual_view_layout = -1;
        s_mipi_preview_step = 1U;
        s_mipi_show_count = 0U;
        s_mipi_packed_display = false;
        s_dual_zero_active = false;
        s_mipi_zero_layer = DISPLAY_FRAME_LAYER_1;
        s_mipi_zero_offset = 0U;
        s_dual_lcd = LCD_BoardInitialize(LCD_STARTUP_TFP410);
        if (s_dual_lcd == NULL) {
            return FSP_ERR_NOT_OPEN;
        }
    }
    if (s_dual_lcd->x_length != 1280U || s_dual_lcd->y_length != 720U ||
        s_dual_lcd->color_format != LCD_COLOR_FORMAT_RGB565) {
        return FSP_ERR_UNSUPPORTED;
    }
    return FSP_SUCCESS;
}

static uint32_t cameraDualLcdWait(void)
{
    TickType_t begin = xTaskGetTickCount();
    do {
        bool idle = false;
        uint32_t err = LCD_IsIdle(s_dual_lcd, &idle);
        if (err != FSP_SUCCESS) {
            return err;
        }
        if (idle) {
            return FSP_SUCCESS;
        }
        vTaskDelay(pdMS_TO_TICKS(1U));
    } while (previewElapsedMs(begin) < CAMERA_PREVIEW_LCD_WAIT_MS);
    return FSP_ERR_TIMEOUT;
}

static uint32_t cameraDualPresent(void)
{
    TickType_t begin = xTaskGetTickCount();
    do {
        uint32_t err = LCD_Present(s_dual_lcd);
        if (err != FSP_ERR_IN_USE) {
            return err;
        }
        vTaskDelay(pdMS_TO_TICKS(1U));
    } while (previewElapsedMs(begin) < CAMERA_PREVIEW_LCD_WAIT_MS);
    return FSP_ERR_TIMEOUT;
}

#if CAMERA_EN_MIPI
/* The sensor and VIN must remain running between display calls. Read a
 * newly completed DMA slot into CPU-owned memory and reject the result
 * if the three-slot ring can have returned to that slot during the copy.
 * Decimation is for preview only; snapshots still request full resolution. */
static uint32_t cameraMipiCopyLive(Camera *camera, uint8_t *dst, unsigned step,
                                  uint32_t timeout_ms)
{
    const unsigned width = camera->length;
    const unsigned height = camera->width;
    if (!dst || !step || width % step || height % step) return FSP_ERR_INVALID_ARGUMENT;
    /* Keep a margin before the next frame completion, based on the
     * configured sensor timing. Never accept a cross-frame copy. */
    uint32_t budget_ms = 25U;
    if ((s_mipi_only_running || s_dual_running) && s_mipi_camera.configured_fps > 0.0f) {
        float period = 1000.0f / s_mipi_camera.configured_fps;
        if (period > 10.0f) {
            budget_ms = (uint32_t)(period - 10.0f);
            if (budget_ms > 55U) budget_ms = 55U;
        }
    }
    TickType_t begin = xTaskGetTickCount();
    uint32_t previous = 0U;
    uint32_t err = CameraGetCaptureCnt(camera, &previous);
    if (err != FSP_SUCCESS) return err;
    unsigned attempts = 0U, rejected = 0U;
    uint32_t copy_ms = 0U, frame_changes = 0U;
    do {
        uint32_t count = 0U, after = 0U;
        err = CameraGetCaptureCnt(camera, &count);
        if (err != FSP_SUCCESS) return err;
        if (count != previous) {
            previous = count;
            /* FMS identifies the most recently completed memory slot;
             * FBS is not the completed-memory selector. */
            unsigned slot = R_VIN->MS_b.FMS;
            const uint8_t *src = slot < CAMERA_MIPI_FRAME_COUNT ?
                s_mipi_vin_cfg.output_ctrl.image_buffer[slot] : NULL;
            err = CameraGetCaptureCnt(camera, &after);
            if (err != FSP_SUCCESS) return err;
            if (src && after == count && R_VIN->MS_b.FMS == slot) {
                ++attempts;
                TickType_t copy_begin = xTaskGetTickCount();
                __DMB();
                if (step == 1U) {
                    memcpy(dst, src, (size_t)width * height * 2U);
                } else {
                    uint16_t *out = (uint16_t *)dst;
                    for (unsigned y = 0; y < height; y += step) {
                        const uint16_t *line = (const uint16_t *)src + (size_t)y * width;
                        for (unsigned x = 0; x < width; x += step) *out++ = line[x];
                    }
                }
                __DMB();
                copy_ms = previewElapsedMs(copy_begin);
                bool copied = err == FSP_SUCCESS;
                err = CameraGetCaptureCnt(camera, &after);
                if (err != FSP_SUCCESS) return err;
                unsigned latest = R_VIN->MS_b.FMS;
                /* Require a copy entirely within the same completion
                 * interval. Do not assume an additional frame is safe. */
                if (copied && after == count && latest == slot && copy_ms <= budget_ms) {
                    return FSP_SUCCESS;
                }
                if (after != count || latest != slot) ++frame_changes;
                ++rejected;
            }
        }
        vTaskDelay(1);
    } while (previewElapsedMs(begin) < timeout_ms);
    printf("MIPI_LIVE_COPY: step=%u count=%lu attempts=%u rejected=%u copy_ms=%lu budget=%lu frame_change=%lu MS=%08lX\r\n",
           step, (unsigned long)previous, attempts, rejected, (unsigned long)copy_ms,
           (unsigned long)budget_ms, (unsigned long)frame_changes,
           (unsigned long)R_VIN->MS);
    return FSP_ERR_TIMEOUT;
}

/* Only expand a CPU-owned, verified complete preview frame. The live VIN
 * buffer is never read by this operation. Retain native display geometry
 * even if the capture-copy window requires a lower preview sampling rate. */
static void cameraMipiExpandPreview(uint16_t width, uint16_t height, unsigned step)
{
    const uint16_t *src = (const uint16_t *)s_dual_view_scaled;
    uint16_t *dst = (uint16_t *)s_dual_view_frame;
    for (unsigned y = 0; y < height; y += step) {
        uint16_t *row = dst + (size_t)y * width;
        for (unsigned x = 0; x < width; x += step) {
            uint16_t pixel = *src++;
            for (unsigned i = 0; i < step; ++i) row[x + i] = pixel;
        }
        for (unsigned j = 1; j < step; ++j) {
            memcpy(row + (size_t)j * width, row, (size_t)width * 2U);
        }
    }
}

/* Called in the VIN frame-completion ISR. The display always follows the
 * most recent completed slot, independent of Python scheduling. With three
 * rotating buffers, the preceding displayed slot is not the next write
 * target. Stop requesting captures if the rotation or latch deadline fails. */
static void cameraMipiZeroFrame(uint8_t slot, uint32_t count)
{
    if (!s_mipi_packed_display || s_mipi_zero_error != FSP_SUCCESS) return;
    if (slot >= CAMERA_MIPI_FRAME_COUNT ||
        (s_mipi_zero_submitted &&
         (count != s_mipi_zero_last_count + 1U ||
          slot != (s_mipi_zero_last_slot + 1U) % CAMERA_MIPI_FRAME_COUNT))) {
        s_mipi_zero_bad_slot = slot;
        s_mipi_zero_bad_count = count;
        s_mipi_zero_error = FSP_ERR_INVALID_DATA;
        R_VIN->FC_b.CC = 0U;
        return;
    }
    const display_instance_t *glcdc = (const display_instance_t *)s_dual_lcd->peri_1;
    __DMB();
    uint32_t err = glcdc->p_api->bufferChange(glcdc->p_ctrl,
        (uint8_t *)s_mipi_vin_cfg.output_ctrl.image_buffer[slot] + s_mipi_zero_offset,
        s_mipi_zero_layer);
    /* Before the first successful submission the layer still scans its LCD
     * allocation, not a VIN slot. A busy shadow register is safe to retry
     * on the next completed frame. Once a VIN slot is published, retain
     * the existing fail-stop guard against recycling a displayed slot. */
    if (err == FSP_ERR_INVALID_UPDATE_TIMING && s_mipi_zero_submitted == 0U) {
        return;
    }
    if (err != FSP_SUCCESS) {
        s_mipi_zero_bad_slot = slot;
        s_mipi_zero_bad_count = count;
        s_mipi_zero_error = err;
        R_VIN->FC_b.CC = 0U;
        return;
    }
    s_mipi_zero_last_slot = slot;
    s_mipi_zero_last_count = count;
    ++s_mipi_zero_submitted;
}

/* Configure layer geometry once, then the VIN ISR changes only its base
 * address at each complete frame. No CPU or DMAC image copy for preview. */
static uint32_t cameraMipiShowNative(uint16_t width, uint16_t height)
{
    LCD_DeviceType *lcd = s_dual_lcd;
    uint32_t err = FSP_SUCCESS;
    if (!s_mipi_packed_display) {
        const display_instance_t *glcdc = (const display_instance_t *)lcd->peri_1;
        display_runtime_cfg_t cfg = {
            .input = glcdc->p_cfg->input[0],
            .layer = glcdc->p_cfg->layer[0],
        };
        cfg.input.p_base = (uint32_t *)lcd->graphic_mem_1;
        cfg.input.hsize = width;
        cfg.input.vsize = height;
        /* RA GLCDC FSP uses stride in pixels for RGB565. */
        cfg.input.hstride = width;
        cfg.layer.coordinate.x = (1280U - width) / 2U;
        cfg.layer.coordinate.y = (720U - height) / 2U;
        TickType_t begin = xTaskGetTickCount();
        do {
            uint32_t primask = __get_PRIMASK();
            __disable_irq();
            err = glcdc->p_api->layerChange(glcdc->p_ctrl, &cfg, DISPLAY_FRAME_LAYER_1);
            if (err == FSP_SUCCESS) {
                __DMB();
            }
            __set_PRIMASK(primask);
            if (err != FSP_ERR_INVALID_UPDATE_TIMING) break;
            vTaskDelay(1);
        } while (previewElapsedMs(begin) < CAMERA_PREVIEW_LCD_WAIT_MS);
        if (err != FSP_SUCCESS) return err;
        begin = xTaskGetTickCount();
        while (R_GLCDC->GR[DISPLAY_FRAME_LAYER_1].VEN_b.PVEN) {
            if (previewElapsedMs(begin) >= 100U) return FSP_ERR_TIMEOUT;
            vTaskDelay(1);
        }
        s_mipi_zero_submitted = 0U;
        s_mipi_zero_error = FSP_SUCCESS;
        s_mipi_zero_layer = DISPLAY_FRAME_LAYER_1;
        s_mipi_zero_offset = 0U;
        s_mipi_packed_display = true;
        OV5640_SetMIPIFrameHook(cameraMipiZeroFrame);
    }
    uint32_t before = s_mipi_zero_submitted;
    TickType_t begin = xTaskGetTickCount();
    do {
        if (s_mipi_zero_error != FSP_SUCCESS) {
            printf("MIPI_ZERO: rotation/latch error=%lu slot=%u count=%lu\r\n",
                   (unsigned long)s_mipi_zero_error, (unsigned)s_mipi_zero_last_slot,
                   (unsigned long)s_mipi_zero_last_count);
            return s_mipi_zero_error;
        }
        if (s_mipi_zero_submitted != before &&
            !R_GLCDC->GR[DISPLAY_FRAME_LAYER_1].VEN_b.PVEN) return FSP_SUCCESS;
        vTaskDelay(1);
    } while (previewElapsedMs(begin) < 600U);
    return FSP_ERR_TIMEOUT;
}

/* Wait for the hardware shadow registers to latch at vertical sync.
 * No image buffer may be recycled while a layer still refers to it. */
static uint32_t cameraDualLayerWait(display_frame_layer_t layer)
{
    TickType_t begin = xTaskGetTickCount();
    while (R_GLCDC->GR[layer].VEN_b.PVEN) {
        if (previewElapsedMs(begin) >= 100U) return FSP_ERR_TIMEOUT;
        vTaskDelay(1);
    }
    return FSP_SUCCESS;
}

static uint32_t cameraDualLayerSetup(display_frame_layer_t layer,
    uint16_t width, uint16_t height, uint16_t stride, int16_t x, int16_t y)
{
    const display_instance_t *glcdc = (const display_instance_t *)s_dual_lcd->peri_1;
    display_runtime_cfg_t cfg = {
        .input = glcdc->p_cfg->input[0],
        .layer = glcdc->p_cfg->layer[0],
    };
    /* Start from the zeroed LCD allocation, not a live capture slot. */
    cfg.input.p_base = (uint32_t *)s_dual_lcd->graphic_mem_1;
    cfg.input.hsize = width;
    cfg.input.vsize = height;
    cfg.input.hstride = stride;
    cfg.layer.coordinate.x = x;
    cfg.layer.coordinate.y = y;
    uint32_t err = cameraDualLayerWait(layer);
    if (err != FSP_SUCCESS) return err;
    TickType_t begin = xTaskGetTickCount();
    do {
        err = glcdc->p_api->layerChange(glcdc->p_ctrl, &cfg, layer);
        if (err != FSP_ERR_INVALID_UPDATE_TIMING) break;
        vTaskDelay(1);
    } while (previewElapsedMs(begin) < 100U);
    if (err != FSP_SUCCESS) {
        printf("DUAL_ZERO: layer=%u setup err=%lu\r\n",
               (unsigned)layer + 1U, (unsigned long)err);
        return err;
    }
    return cameraDualLayerWait(layer);
}

/* Dual preview: independent GLCDC layers, no CPU scaling/compositing.
 * Crop at scanout using the stored frame's actual row stride. */
static uint32_t cameraDualShowZero(void)
{
    if (!s_dual_zero_active) {
        uint16_t width = s_mipi_camera.camera.length;
        uint16_t height = s_mipi_camera.camera.width;
        if (width < 640U || height < 480U) return FSP_ERR_UNSUPPORTED;
        size_t offset = ((size_t)((height - 480U) / 2U) * width +
                         (width - 640U) / 2U) * 2U;
        if (offset & 63U) {
            printf("DUAL_ZERO: crop alignment offset=%lu\r\n", (unsigned long)offset);
            return FSP_ERR_INVALID_ALIGNMENT;
        }
        if (s_dual_view_layout != -1) return FSP_ERR_IN_USE;
        uint32_t err = cameraDualLayerSetup(DISPLAY_FRAME_LAYER_1, 640U, 480U,
                                             640U, 0, 120);
        if (err != FSP_SUCCESS) {
            printf("DUAL_ZERO: layer1 init err=%lu\r\n", (unsigned long)err);
            return err;
        }
        err = cameraDualLayerSetup(DISPLAY_FRAME_LAYER_2, 640U, 480U,
                                   width, 640, 120);
        if (err != FSP_SUCCESS) {
            printf("DUAL_ZERO: layer2 init err=%lu\r\n", (unsigned long)err);
            return err;
        }
        if (xSemaphoreTake(s_dual_dvp_lock, pdMS_TO_TICKS(500U)) != pdTRUE)
            return FSP_ERR_TIMEOUT;
        s_mipi_zero_layer = DISPLAY_FRAME_LAYER_2;
        s_mipi_zero_offset = offset;
        s_mipi_zero_submitted = 0U;
        s_mipi_zero_error = FSP_SUCCESS;
        s_dual_zero_dvp_count = 0U;
        s_dual_zero_pace_ms = 0U;
        s_mipi_packed_display = true;
        s_dual_zero_active = true;
        OV5640_SetMIPIFrameHook(cameraMipiZeroFrame);
        xSemaphoreGive(s_dual_dvp_lock);
    }
    uint32_t dvp_before = s_dual_zero_dvp_count;
    uint32_t mipi_before = s_mipi_zero_submitted;
    TickType_t begin = xTaskGetTickCount();
    do {
        if (s_dual_dvp_error != FSP_SUCCESS) {
            printf("DUAL_ZERO: DVP worker err=%lu\r\n", (unsigned long)s_dual_dvp_error);
            return s_dual_dvp_error;
        }
        if (s_mipi_zero_error != FSP_SUCCESS) {
            printf("DUAL_ZERO: MIPI err=%lu bad_slot=%lu bad_count=%lu previous_slot=%u previous_count=%lu submitted=%lu\r\n",
                   (unsigned long)s_mipi_zero_error, (unsigned long)s_mipi_zero_bad_slot,
                   (unsigned long)s_mipi_zero_bad_count, (unsigned)s_mipi_zero_last_slot,
                   (unsigned long)s_mipi_zero_last_count, (unsigned long)s_mipi_zero_submitted);
            return s_mipi_zero_error;
        }
        if (s_dual_zero_dvp_count != dvp_before &&
            s_mipi_zero_submitted != mipi_before &&
            !R_GLCDC->GR[DISPLAY_FRAME_LAYER_2].VEN_b.PVEN) {
            ++s_mipi_show_count;
            if (s_mipi_show_count <= 3U || s_mipi_show_count % 10U == 0U) {
                printf("DUAL_ZERO: DVP=%lu MIPI=%lu underflow=%lu/%lu pace_ms=%lu\r\n",
                       (unsigned long)s_dual_zero_dvp_count,
                       (unsigned long)s_mipi_zero_submitted,
                       (unsigned long)s_dual_lcd->gr1_underflow_cnt,
                       (unsigned long)s_dual_lcd->gr2_underflow_cnt,
                       (unsigned long)s_dual_zero_pace_ms);
            }
            return FSP_SUCCESS;
        }
        vTaskDelay(1);
    } while (previewElapsedMs(begin) < 1000U);
    uint32_t captured = 0U;
    (void)CameraGetCaptureCnt(&s_mipi_camera.camera, &captured);
    printf("DUAL_ZERO: timeout DVP=%lu MIPI captured=%lu submitted=%lu VIN_FC=%08lX GR2_pending=%u\r\n",
           (unsigned long)s_dual_zero_dvp_count, (unsigned long)captured,
           (unsigned long)s_mipi_zero_submitted, (unsigned long)R_VIN->FC,
           (unsigned)R_GLCDC->GR[DISPLAY_FRAME_LAYER_2].VEN_b.PVEN);
    return FSP_ERR_TIMEOUT;
}
#endif

uint32_t CameraDual_ShowFrame(CameraInterfaceEnum interface)
{
    if (s_dual_zero_active) return FSP_ERR_IN_USE;
    if (interface != CAMERA_INTERFACE_DVP &&
        interface != CAMERA_INTERFACE_MIPI_CSI) {
        return FSP_ERR_INVALID_ARGUMENT;
    }
    if (!s_dual_running && !(s_mipi_only_running && interface == CAMERA_INTERFACE_MIPI_CSI)) {
        return FSP_ERR_NOT_OPEN;
    }
    uint32_t err = cameraDualDisplayPrepare();
    if (err != FSP_SUCCESS) {
        printf("CAMERA_SHOW: HDMI prepare err=%lu\r\n", (unsigned long)err);
        return err;
    }
    err = cameraDualLcdWait();
    if (err != FSP_SUCCESS) {
        printf("CAMERA_SHOW: HDMI idle wait err=%lu\r\n", (unsigned long)err);
        return err;
    }
    uint16_t width = interface == CAMERA_INTERFACE_DVP ? 640U : s_mipi_camera.camera.length;
    uint16_t height = interface == CAMERA_INTERFACE_DVP ? 480U : s_mipi_camera.camera.width;
#if CAMERA_EN_MIPI
    if (s_mipi_only_running && interface == CAMERA_INTERFACE_MIPI_CSI) {
        TickType_t begin = xTaskGetTickCount();
        err = cameraMipiShowNative(width, height);
        if (err == FSP_SUCCESS) {
            ++s_mipi_show_count;
            if (s_mipi_show_count <= 3U || s_mipi_show_count % 10U == 0U) {
                uint32_t captured = 0U;
                (void)CameraGetCaptureCnt(&s_mipi_camera.camera, &captured);
                printf("MIPI_ZERO: submitted=%lu captured=%lu size=%ux%u show_ms=%lu HDMI_underflow=%lu/%lu\r\n",
                       (unsigned long)s_mipi_zero_submitted, (unsigned long)captured,
                       (unsigned)width, (unsigned)height, (unsigned long)previewElapsedMs(begin),
                       (unsigned long)s_dual_lcd->gr1_underflow_cnt,
                       (unsigned long)s_dual_lcd->gr2_underflow_cnt);
            }
        } else {
            printf("MIPI_NATIVE: err=%lu\r\n", (unsigned long)err);
        }
        return err;
    }
    if (interface == CAMERA_INTERFACE_MIPI_CSI) {
        /* Prefer native resolution. If the complete-frame copy cannot
         * meet the proven safe window, keep the display rectangle full
         * size using a stable downsampled frame instead. */
        unsigned step = s_mipi_preview_step;
        do {
            uint8_t *destination = step == 1U ? s_dual_view_frame : s_dual_view_scaled;
            err = cameraMipiCopyLive(&s_mipi_camera.camera, destination, step, 600U);
            if (err != FSP_ERR_TIMEOUT || step == 4U) break;
            step *= 2U;
        } while (true);
        if (err == FSP_SUCCESS) {
            if (s_mipi_preview_step != step) {
                printf("MIPI_SHOW: preview sampling step=%u, native copy too slow\r\n", step);
            }
            s_mipi_preview_step = step;
            if (step > 1U) cameraMipiExpandPreview(width, height, step);
        }
    } else
#endif
    {
        err = CameraDual_CopyFrame(interface, s_dual_view_frame,
                                   CAMERA_DUAL_VIEW_FRAME_BYTES, 1500U);
    }
    if (err != FSP_SUCCESS) {
        printf("CAMERA_SHOW: frame copy err=%lu\r\n", (unsigned long)err);
        return err;
    }
    int layout = (int)interface + ((int)width << 8);
    if (s_dual_view_layout != layout) {
        s_dual_view_layout = -1;
        err = LCD_Fill(s_dual_lcd, LCD_COLOR_RGB565_BLACK);
    }
    if (err == FSP_SUCCESS) {
        err = LCD_DrawBitmap(s_dual_lcd, (1280U - width) / 2U,
                             (720U - height) / 2U, width, height,
                             s_dual_view_frame);
    }
    if (err == FSP_SUCCESS) {
        err = cameraDualPresent();
    }
    s_dual_view_layout = err == FSP_SUCCESS ? layout : -1;
    if (err != FSP_SUCCESS) printf("CAMERA_SHOW: draw/present err=%lu\r\n", (unsigned long)err);
    if (err == FSP_SUCCESS && interface == CAMERA_INTERFACE_MIPI_CSI) {
        ++s_mipi_show_count;
        if (s_mipi_show_count <= 3U || s_mipi_show_count % 30U == 0U) {
            uint32_t captured = 0U;
            (void)CameraGetCaptureCnt(&s_mipi_camera.camera, &captured);
            printf("MIPI_SHOW: submitted=%lu captured=%lu size=%ux%u sampled=%ux%u HDMI_underflow=%lu/%lu\r\n",
                   (unsigned long)s_mipi_show_count, (unsigned long)captured,
                   (unsigned)width, (unsigned)height,
                   (unsigned)width / s_mipi_preview_step,
                   (unsigned)height / s_mipi_preview_step,
                   (unsigned long)s_dual_lcd->gr1_underflow_cnt,
                   (unsigned long)s_dual_lcd->gr2_underflow_cnt);
        }
    }
    return err;
}

uint32_t CameraDual_ShowBoth(void)
{
#if !CAMERA_EN_MIPI
    return FSP_ERR_UNSUPPORTED;
#else
    if (!s_dual_running) {
        return FSP_ERR_NOT_OPEN;
    }
    /* Board test: allow capture to settle for one second before the first
     * HDMI initialization. Do not delay subsequent display calls. */
    if (s_dual_lcd == NULL && s_dvp_camera.camera.model == CAMERA_MODEL_OV7725) {
        uint32_t elapsed = previewElapsedMs(s_dual_started_at);
        if (elapsed < 1000U) {
            vTaskDelay(pdMS_TO_TICKS(1000U - elapsed) + 1U);
        }
    }
    uint32_t err = cameraDualDisplayPrepare();
    if (err != FSP_SUCCESS) {
        printf("CAMERA_DUAL: HDMI prepare err=%lu\r\n", (unsigned long)err);
        return err;
    }
    err = cameraDualLcdWait();
    if (err != FSP_SUCCESS) {
        printf("CAMERA_DUAL: HDMI idle err=%lu\r\n", (unsigned long)err);
        return err;
    }
    if (s_dvp_camera.camera.model == CAMERA_MODEL_OV7725) {
        return cameraDualShowZero();
    }
    /* Acquire the right panel first. Never publish a left-only frame
     * on a failed MIPI copy. Sample directly into the preview buffer,
     * instead of copying 1.2 MB and then resizing it again. */
    unsigned step = s_mipi_preview_step < 2U ? 2U : s_mipi_preview_step;
    do {
        err = cameraMipiCopyLive(&s_mipi_camera.camera, s_dual_view_scaled,
                                step, 600U);
        if (err != FSP_ERR_TIMEOUT || step == 4U) break;
        step *= 2U;
    } while (true);
    if (err != FSP_SUCCESS) {
        printf("CAMERA_DUAL: MIPI frame unavailable, err=%lu\r\n",
               (unsigned long)err);
        return err;
    }
    s_mipi_preview_step = step;
    uint16_t width = s_mipi_camera.camera.length / step;
    uint16_t height = s_mipi_camera.camera.width / step;
    const int layout = -100 - (int)step;
    if (s_dual_view_layout != layout) {
        s_dual_both_drawn = 0U;
        s_dual_view_layout = layout;
    }
    /* Both panels will be completely overwritten. No need to copy the
     * preceding front buffer back to the next writable buffer. Clear
     * each of the two buffers only when the panel geometry changes. */
    s_dual_lcd->dirty_submitted.valid = false;
    if (s_dual_both_drawn < 2U) {
        err = LCD_Fill(s_dual_lcd, LCD_COLOR_RGB565_BLACK);
        if (err != FSP_SUCCESS) return err;
    }
    if (s_dvp_camera.camera.model == CAMERA_MODEL_OV7725) {
        TickType_t begin = xTaskGetTickCount();
        bool drawn = false;
        do {
            if (s_dual_dvp_error != FSP_SUCCESS) return s_dual_dvp_error;
            if (!s_dual_dvp_worker_active) return FSP_ERR_NOT_OPEN;
            if (xSemaphoreTake(s_dual_dvp_lock, 1) == pdTRUE) {
                if (s_dual_dvp_latest != NULL) {
                    /* Hold the worker lock until LCD_DrawBitmap has copied
                     * the completed CEU frame into the writable LCD buffer. */
                    err = LCD_DrawBitmap(s_dual_lcd, 0U, 120U, 640U, 480U,
                                         s_dual_dvp_latest);
                    drawn = true;
                }
                xSemaphoreGive(s_dual_dvp_lock);
                if (drawn) break;
            }
            vTaskDelay(1);
        } while (previewElapsedMs(begin) < 1500U);
        if (!drawn) return FSP_ERR_TIMEOUT;
    } else {
        err = CameraDual_CopyFrame(CAMERA_INTERFACE_DVP, s_dual_view_frame,
                                   CAMERA_DUAL_VIEW_FRAME_BYTES, 1500U);
        if (err == FSP_SUCCESS) {
            err = LCD_DrawBitmap(s_dual_lcd, 0U, 120U, 640U, 480U,
                                 s_dual_view_frame);
        }
    }
    if (err != FSP_SUCCESS) return err;
    err = LCD_DrawBitmap(s_dual_lcd, 640U + (640U - width) / 2U,
                         (720U - height) / 2U, width, height, s_dual_view_scaled);
    if (err == FSP_SUCCESS) err = cameraDualPresent();
    if (err == FSP_SUCCESS) {
        if (s_dual_both_drawn < 2U) ++s_dual_both_drawn;
        ++s_mipi_show_count;
        if (s_mipi_show_count <= 3U || s_mipi_show_count % 10U == 0U) {
            uint32_t dvp_count = 0U, mipi_count = 0U;
            (void)CameraGetCaptureCnt(&s_dvp_camera.camera, &dvp_count);
            (void)CameraGetCaptureCnt(&s_mipi_camera.camera, &mipi_count);
            printf("CAMERA_DUAL: shown=%lu DVP=%lu MIPI=%lu right=%ux%u underflow=%lu/%lu\r\n",
                   (unsigned long)s_mipi_show_count, (unsigned long)dvp_count,
                   (unsigned long)mipi_count, (unsigned)width, (unsigned)height,
                   (unsigned long)s_dual_lcd->gr1_underflow_cnt,
                   (unsigned long)s_dual_lcd->gr2_underflow_cnt);
        }
    }
    return err;
#endif
}

bool CameraDual_IsRunning(void)
{
    return s_dual_running;
}

uint32_t Camera_BoardMirror(CameraInterfaceEnum interface, bool set, bool enable, uint8_t *readback)
{
    CameraBoardState *state = cameraBoardState(interface);
    if (state == NULL || readback == NULL) {
        return FSP_ERR_INVALID_ARGUMENT;
    }
    if ((!s_dual_running && !(s_mipi_only_running && interface == CAMERA_INTERFACE_MIPI_CSI)) ||
        !state->initialized || state->camera.i2c == NULL) {
        return FSP_ERR_NOT_OPEN;
    }
    return cameraSensorMirror(&state->camera, set, enable, readback);
}

static uint32_t cameraSensorMirror(Camera *camera, bool set, bool enable, uint8_t *readback)
{
    uint16_t reg;
    uint8_t mask, addr_width;
    if (camera->model == CAMERA_MODEL_OV7725) {
        reg = 0x0CU;
        mask = 0x40U;
        addr_width = 1U;
    } else if (camera->model == CAMERA_MODEL_OV5640) {
        reg = 0x3821U;
        mask = 0x06U;
        addr_width = 2U;
    } else {
        return FSP_ERR_UNSUPPORTED;
    }
    uint8_t value;
    uint32_t err = IIC_ReadRegSCCB(camera->i2c, camera->i2c_address, reg, addr_width, &value);
    if (err != FSP_SUCCESS) {
        return err;
    }
    if (set) {
        uint8_t target = (uint8_t)((value & ~mask) | (enable ? mask : 0U));
        if (target != value) {
            err = IIC_WriteReg(camera->i2c, camera->i2c_address, reg, addr_width, target, 1U);
            if (err != FSP_SUCCESS) {
                return err;
            }
        }
        err = IIC_ReadRegSCCB(camera->i2c, camera->i2c_address, reg, addr_width, &value);
        if (err != FSP_SUCCESS) {
            return err;
        }
        if ((value & mask) != (target & mask)) {
            return FSP_ERR_INVALID_DATA;
        }
    }
    *readback = value;
    return FSP_SUCCESS;
}

bool CameraMIPI_IsActive(void)
{
    return s_mipi_only_owned;
}

bool CameraMIPI_IsRunning(void)
{
    return s_mipi_only_running;
}

uint32_t CameraMIPI_Stop(void)
{
    s_mipi_only_running = false;
    if (!s_mipi_only_owned) {
        return FSP_SUCCESS;
    }
#if CAMERA_EN_MIPI
    OV5640_SetMIPIFrameHook(NULL);
    if (s_mipi_packed_display && s_mipi_camera.initialized) {
        R_VIN->FC_b.CC = 0U;
    }
#endif
    /* Release optional HDMI resources as well as VIN/CSI. Never touch CEU
     * or GPT10. Retain ownership on cleanup failure. */
    if (s_dual_lcd != NULL) {
        uint32_t lcd_err = LCD_BoardDeinitialize(s_dual_lcd);
        if (lcd_err != FSP_SUCCESS) return lcd_err;
        s_dual_lcd = NULL;
    }
    s_mipi_packed_display = false;
    /* GLCDC must be closed before returning its VIN-backed memory. */
    uint32_t err = Camera_BoardDeinitializeInterface(CAMERA_INTERFACE_MIPI_CSI);
    if (s_dual_lcd == NULL && s_dual_view_allocation != NULL) {
        s_dual_view_frame = NULL;
        s_dual_view_scaled = NULL;
        vPortFree(s_dual_view_allocation);
        s_dual_view_allocation = NULL;
    }
    if (err == FSP_SUCCESS) {
        taskENTER_CRITICAL();
        s_mipi_only_owned = false;
        taskEXIT_CRITICAL();
    }
    return err;
}

uint32_t CameraMIPI_Start(Camera **mipi)
{
    if (mipi == NULL) {
        return FSP_ERR_INVALID_POINTER;
    }
    *mipi = NULL;
#if CAMERA_EN_MIPI
    /* Reserve the camera resources before touching the shared SCCB bus.
     * Only the MIPI sensor runs: isolate the idle DVP OV5640 at 0x3C
     * instead of starting DVP and remapping its SCCB address. */
    taskENTER_CRITICAL();
    bool busy = s_mipi_only_owned || s_dual_owned || s_preview_active ||
        cameraPreviewHasResources() || s_dvp_camera.initialized ||
        s_mipi_camera.initialized || s_dvp_camera.owned_bus != NULL ||
        s_mipi_camera.owned_bus != NULL ||
        s_dvp_camera.frame_allocation != NULL ||
        s_mipi_camera.frame_allocation != NULL;
    if (!busy) {
        s_mipi_only_owned = true;
    }
    taskEXIT_CRITICAL();
    if (busy) {
        return FSP_ERR_IN_USE;
    }

    Camera *camera = NULL;
    uint32_t err = OV5640_HoldReset(CAMERA_INTERFACE_DVP);
    if (err != FSP_SUCCESS) {
        goto fail;
    }
    err = OV5640_HoldReset(CAMERA_INTERFACE_MIPI_CSI);
    if (err != FSP_SUCCESS) {
        goto fail;
    }
    err = Camera_BoardInitializeMIPI(&camera);
    if (err != FSP_SUCCESS) {
        goto fail;
    }
    if (s_mipi_settings.fps == 0U) {
        /* 1095 -> 2104 lines: nominal 28.83 -> 15.0 FPS, without
         * changing the known-good PLL or CSI link timing. */
        err = OV5640_SetMIPIFrameLength(2104U);
        if (err != FSP_SUCCESS) goto fail;
    }
    err = cameraApplyFPS(&s_mipi_camera, &s_mipi_settings);
    if (err != FSP_SUCCESS) {
        goto fail;
    }
    printf("CAMERA_MIPI: target=%u (0=init PLL), theoretical=%.2f FPS\r\n",
           (unsigned int)s_mipi_settings.fps,
           (double)s_mipi_camera.configured_fps);
    err = CameraStartCapture(camera, NULL);
    if (err != FSP_SUCCESS) {
        goto fail;
    }
    s_mipi_camera.capture_ready = true;
    s_mipi_only_running = true;
    *mipi = camera;
    return FSP_SUCCESS;

fail:
    {
        uint32_t cleanup = CameraMIPI_Stop();
        return cleanup == FSP_SUCCESS ? err : cleanup;
    }
#else
    return FSP_ERR_UNSUPPORTED;
#endif
}

static void cameraDualDvpWorker(void *arg)
{
    Camera *camera = arg;
    uint8_t *buffers[CAMERA_DUAL_DVP_FRAME_COUNT];
    uintptr_t aligned = ((uintptr_t)s_dvp_camera.frame_allocation + CAMERA_DUAL_DVP_FRAME_ALIGN - 1U)
        & ~((uintptr_t)CAMERA_DUAL_DVP_FRAME_ALIGN - 1U);
    for (uint32_t i = 0; i < CAMERA_DUAL_DVP_FRAME_COUNT; ++i) {
        buffers[i] = (uint8_t *)aligned + i * CAMERA_DUAL_DVP_FRAME_BYTES;
    }
    uint32_t current = 0;
    uint32_t err = FSP_SUCCESS;
    uint32_t last_right_underflow = 0U;
    uint32_t pace_sample = 0U;
    uint32_t last_vin_faults = 0U;
    uint32_t reported_mipi_error = FSP_SUCCESS;
    TickType_t begin = xTaskGetTickCount();
    while (!s_dual_dvp_stop) {
        uint32_t ready = CameraIsCaptureDone(camera);
        if (ready == 0U) {
            if (previewElapsedMs(begin) >= CAMERA_PREVIEW_FRAME_TIMEOUT_MS) {
                err = FSP_ERR_TIMEOUT;
                break;
            }
            vTaskDelay(1);
            continue;
        }
        if (ready != 1U || camera->image_ready != buffers[current]) {
            err = ready == 1U ? FSP_ERR_INVALID_DATA : ready;
            break;
        }
#if CAMERA_EN_MIPI
        if (s_dual_zero_active && !s_dual_dvp_stop) {
            /* CEU is idle here. Throttle only if the right graphics plane
             * actually underflows, without pausing VIN or changing PLL. */
            if (++pace_sample >= 8U) {
                pace_sample = 0U;
                uint32_t right_underflow = s_dual_lcd->gr2_underflow_cnt;
                if (s_mipi_zero_error != FSP_SUCCESS &&
                    s_mipi_zero_error != reported_mipi_error) {
                    reported_mipi_error = s_mipi_zero_error;
                    printf("DUAL_ZERO: asynchronous MIPI error=%lu slot=%lu count=%lu\r\n",
                           (unsigned long)s_mipi_zero_error,
                           (unsigned long)s_mipi_zero_bad_slot,
                           (unsigned long)s_mipi_zero_bad_count);
                }
                OV5640_MIPIDiagnostics diag;
                if (OV5640_GetMIPIDiagnostics(&diag) == FSP_SUCCESS) {
                    uint32_t faults = diag.vin_fifo_overflow + diag.vin_preclip_h_err +
                        diag.vin_preclip_v_err + diag.vin_axi_err + diag.vin_resp_overflow;
                    if (faults != last_vin_faults) {
                        printf("DUAL_ZERO: VIN fifo=%lu clip_h=%lu clip_v=%lu axi=%lu resp=%lu GR2=%lu\r\n",
                               (unsigned long)diag.vin_fifo_overflow,
                               (unsigned long)diag.vin_preclip_h_err,
                               (unsigned long)diag.vin_preclip_v_err,
                               (unsigned long)diag.vin_axi_err,
                               (unsigned long)diag.vin_resp_overflow,
                               (unsigned long)right_underflow);
                        last_vin_faults = faults;
                    }
                }
                if (right_underflow != last_right_underflow &&
                    s_dual_zero_pace_ms < 30U) {
                    s_dual_zero_pace_ms += 5U;
                    printf("DUAL_ZERO: GR2 underflow=%lu DVP pace_ms=%lu\r\n",
                           (unsigned long)right_underflow,
                           (unsigned long)s_dual_zero_pace_ms);
                }
                last_right_underflow = right_underflow;
            }
            if (s_dual_zero_pace_ms) {
                vTaskDelay(pdMS_TO_TICKS(s_dual_zero_pace_ms));
            }
        }
#endif
        if (xSemaphoreTake(s_dual_dvp_lock, portMAX_DELAY) != pdTRUE) {
            err = FSP_ERR_TIMEOUT;
            break;
        }
        s_dual_dvp_latest = buffers[current];
#if CAMERA_EN_MIPI
        if (s_dual_zero_active && !s_dual_dvp_stop) {
            const display_instance_t *glcdc =
                (const display_instance_t *)s_dual_lcd->peri_1;
            /* CEU is idle after a single-frame completion. Keep it idle
             * until GLCDC has actually latched the new display address.
             * The previously displayed buffer can then be recycled. */
            err = cameraDualLayerWait(DISPLAY_FRAME_LAYER_1);
            if (err == FSP_SUCCESS) {
                __DMB();
                err = glcdc->p_api->bufferChange(glcdc->p_ctrl,
                    buffers[current], DISPLAY_FRAME_LAYER_1);
            }
            if (err == FSP_SUCCESS) err = cameraDualLayerWait(DISPLAY_FRAME_LAYER_1);
            if (err != FSP_SUCCESS) {
                xSemaphoreGive(s_dual_dvp_lock);
                break;
            }
            ++s_dual_zero_dvp_count;
        }
#endif
        if (!s_dual_dvp_stop) {
            current = (current + 1U) % CAMERA_DUAL_DVP_FRAME_COUNT;
            err = OV7725_DVP_CaptureNext(buffers[current]);
        }
        xSemaphoreGive(s_dual_dvp_lock);
        if (err != FSP_SUCCESS) {
            break;
        }
        begin = xTaskGetTickCount();
        vTaskDelay(1);
    }
    s_dual_dvp_error = err;
    if (err != FSP_SUCCESS) {
        printf("CAMERA_DUAL: OV7725 worker error=%lu\r\n", (unsigned long)err);
    }
    /* No further camera or buffer access after publishing exit. */
    s_dual_dvp_worker_active = false;
    vTaskDelete(NULL);
}

uint32_t CameraDual_CopyFrame(CameraInterfaceEnum interface, uint8_t *buffer,
    size_t size, uint32_t timeout_ms)
{
    CameraBoardState *state = cameraBoardState(interface);
    if (state == NULL || buffer == NULL) {
        return FSP_ERR_INVALID_ARGUMENT;
    }
    if ((!s_dual_running && !(s_mipi_only_running && interface == CAMERA_INTERFACE_MIPI_CSI)) || !state->initialized) {
        return FSP_ERR_NOT_OPEN;
    }
    Camera *camera = &state->camera;
    size_t bytes = (size_t)camera->length * camera->width * 2U;
    if (size < bytes) {
        return FSP_ERR_INVALID_ARGUMENT;
    }
    if (interface == CAMERA_INTERFACE_DVP && camera->model == CAMERA_MODEL_OV7725) {
        TickType_t begin = xTaskGetTickCount();
        do {
            if (s_dual_dvp_error != FSP_SUCCESS) {
                return s_dual_dvp_error;
            }
            if (!s_dual_dvp_worker_active) {
                return FSP_ERR_NOT_OPEN;
            }
            if (xSemaphoreTake(s_dual_dvp_lock, 1) == pdTRUE) {
                bool ready = s_dual_dvp_latest != NULL;
                if (ready) {
                    memcpy(buffer, s_dual_dvp_latest, bytes);
                }
                xSemaphoreGive(s_dual_dvp_lock);
                if (ready) {
                    return FSP_SUCCESS;
                }
            }
            vTaskDelay(1);
        } while (previewElapsedMs(begin) < timeout_ms);
        return FSP_ERR_TIMEOUT;
    }
#if CAMERA_EN_MIPI
    if (interface == CAMERA_INTERFACE_MIPI_CSI) {
        return cameraMipiCopyLive(camera, buffer, 1U, timeout_ms);
    }
#endif
    /* Legacy DVP OV5640 path: stop before reading its capture buffer. */
    TickType_t begin = xTaskGetTickCount();
    uint32_t count = 0;
    uint32_t err = CameraGetCaptureCnt(camera, &count);
    if (err != FSP_SUCCESS) {
        return err;
    }
    uint32_t initial_count = count;
    do {
        err = CameraGetCaptureCnt(camera, &count);
        if (err != FSP_SUCCESS) {
            return err;
        }
        if (count != initial_count) {
            break;
        }
        if (previewElapsedMs(begin) >= timeout_ms) {
            return FSP_ERR_TIMEOUT;
        }
        vTaskDelay(pdMS_TO_TICKS(1U));
    } while (true);

    err = CameraStopCapture(camera);
    if (err != FSP_SUCCESS) {
        s_dual_running = false;
        s_mipi_only_running = false;
        return err;
    }
    /* No Python allocation or exception can occur while this path is stopped. */
    uint32_t ready = CameraIsCaptureDone(camera);
    if (ready == 1U && camera->image_ready != NULL) {
        memcpy(buffer, camera->image_ready, bytes);
        err = FSP_SUCCESS;
    } else {
        err = FSP_ERR_TIMEOUT;
    }
    uint32_t restart = CameraStartCapture(camera, NULL);
    if (restart != FSP_SUCCESS) {
        s_dual_running = false;
        s_mipi_only_running = false;
        return restart;
    }
    return err;
}

uint32_t CameraDual_Stop(void)
{
    s_dual_running = false;
    if (!s_dual_owned) {
        return FSP_SUCCESS;
    }
    s_dual_dvp_stop = true;
    TickType_t worker_stop_begin = xTaskGetTickCount();
    while (s_dual_dvp_worker_active) {
        if (previewElapsedMs(worker_stop_begin) >= CAMERA_PREVIEW_FRAME_TIMEOUT_MS) {
            return FSP_ERR_TIMEOUT;
        }
        vTaskDelay(1);
    }
    s_dual_dvp_latest = NULL;
#if CAMERA_EN_MIPI
    if (s_dual_zero_active) {
        OV5640_SetMIPIFrameHook(NULL);
        R_VIN->FC_b.CC = 0U;
        /* Both layers reference camera memory. Close HDMI before freeing
         * either ring, and retain resources if that close fails. */
        if (s_dual_lcd != NULL) {
            uint32_t lcd_err = LCD_BoardDeinitialize(s_dual_lcd);
            if (lcd_err != FSP_SUCCESS) return lcd_err;
            s_dual_lcd = NULL;
        }
        s_dual_zero_active = false;
        s_mipi_packed_display = false;
    }
#endif
    uint32_t err = Camera_BoardDeinitializeInterface(CAMERA_INTERFACE_MIPI_CSI);
    uint32_t dvp_err = Camera_BoardDeinitializeInterface(CAMERA_INTERFACE_DVP);
    if (err == FSP_SUCCESS) {
        err = dvp_err;
    }
    if (s_dual_lcd != NULL) {
        uint32_t lcd_err = LCD_BoardDeinitialize(s_dual_lcd);
        if (lcd_err == FSP_SUCCESS) {
            s_dual_lcd = NULL;
        }
        if (err == FSP_SUCCESS) {
            err = lcd_err;
        }
    }
    if (s_dual_lcd == NULL && s_dual_view_allocation != NULL) {
        s_dual_view_frame = NULL;
        s_dual_view_scaled = NULL;
        vPortFree(s_dual_view_allocation);
        s_dual_view_allocation = NULL;
    }
    if (!s_dvp_camera.initialized && s_dual_xclk_open) {
        uint32_t clock_err = s_xclk.p_api->stop(s_xclk.p_ctrl);
        if (clock_err == FSP_SUCCESS) {
            clock_err = s_xclk.p_api->close(s_xclk.p_ctrl);
        }
        if (clock_err == FSP_SUCCESS) {
            s_dual_xclk_open = false;
        }
        if (err == FSP_SUCCESS) {
            err = clock_err;
        }
    }
    if (err == FSP_SUCCESS) {
        taskENTER_CRITICAL();
        s_dual_owned = false;
        taskEXIT_CRITICAL();
    }
    return err;
}

uint32_t CameraDual_Start(Camera **dvp, Camera **mipi)
{
    return CameraDual_StartModel(CAMERA_MODEL_OV5640, dvp, mipi);
}

uint32_t CameraDual_StartModel(CameraModelEnum dvp_model, Camera **dvp, Camera **mipi)
{
    if (dvp == NULL || mipi == NULL || dvp == mipi ||
        (dvp_model != CAMERA_MODEL_OV5640 && dvp_model != CAMERA_MODEL_OV7725)) {
        return FSP_ERR_INVALID_ARGUMENT;
    }
    *dvp = NULL;
    *mipi = NULL;
#if CAMERA_EN_DVP && CAMERA_EN_MIPI
    /* Lifecycle/control calls are serialized by the caller. Reserve against
     * the asynchronous preview task before touching its CEU or XCLK. */
    taskENTER_CRITICAL();
    bool busy = s_dual_owned || s_mipi_only_owned || s_preview_active ||
        cameraPreviewHasResources() ||
        s_dvp_camera.initialized || s_mipi_camera.initialized ||
        s_dvp_camera.owned_bus != NULL || s_mipi_camera.owned_bus != NULL ||
        s_dvp_camera.frame_allocation != NULL || s_mipi_camera.frame_allocation != NULL;
    if (!busy) {
        s_dual_owned = true;
    }
    taskEXIT_CRITICAL();
    if (busy) {
        return FSP_ERR_IN_USE;
    }

    Camera *dvp_camera = NULL;
    Camera *mipi_camera = NULL;
    uint32_t err = OV5640_HoldReset(CAMERA_INTERFACE_MIPI_CSI);
    if (err != FSP_SUCCESS) {
        goto fail;
    }
    err = OV5640_HoldReset(CAMERA_INTERFACE_DVP);
    if (err != FSP_SUCCESS) {
        goto fail;
    }
    err = cameraStartXclk();
    if (err != FSP_SUCCESS) {
        goto fail;
    }
    s_dual_xclk_open = true;
    err = Camera_BoardInitialize(dvp_model, &dvp_camera);
    if (err != FSP_SUCCESS) {
        goto fail;
    }

    /* 0x3100 stores the 8-bit SCCB ID (7-bit address shifted left).
     * MIPI stays in reset until DVP acknowledges its new address. */
    if (dvp_model == CAMERA_MODEL_OV5640) {
    err = IIC_WriteReg(dvp_camera->i2c, OV5640_IIC_ADDR, 0x3100, 2U,
                      CAMERA_DUAL_DVP_ADDRESS << 1, 1U);
    if (err != FSP_SUCCESS) {
        goto fail;
    }
    dvp_camera->i2c_address = CAMERA_DUAL_DVP_ADDRESS;
    uint8_t address_readback = 0;
    err = IIC_ReadRegSCCB(dvp_camera->i2c, CAMERA_DUAL_DVP_ADDRESS,
                          0x3100, 2U, &address_readback);
    if (err != FSP_SUCCESS) {
        goto fail;
    }
    if (address_readback != (CAMERA_DUAL_DVP_ADDRESS << 1)) {
        err = FSP_ERR_INVALID_DATA;
        goto fail;
    }
    }
    CAMERA_STARTUP_PRINT("CAMERA_DUAL: DVP=%s SCCB=0x%02X, MIPI=OV5640 SCCB=0x%02X\r\n",
           dvp_model == CAMERA_MODEL_OV7725 ? "OV7725" : "OV5640",
           (unsigned int)dvp_camera->i2c_address, (unsigned int)OV5640_IIC_ADDR);

    const size_t bytes = CAMERA_DUAL_DVP_FRAME_BYTES * CAMERA_DUAL_DVP_FRAME_COUNT;
    void *allocation = pvPortMalloc(bytes + CAMERA_DUAL_DVP_FRAME_ALIGN - 1U);
    if (allocation == NULL) {
        err = FSP_ERR_OUT_OF_MEMORY;
        goto fail;
    }
    uintptr_t aligned = ((uintptr_t)allocation + CAMERA_DUAL_DVP_FRAME_ALIGN - 1U)
        & ~((uintptr_t)CAMERA_DUAL_DVP_FRAME_ALIGN - 1U);
    if (aligned < SDRAM_BASE_ADDR || aligned > SDRAM_END_ADDR - bytes) {
        vPortFree(allocation);
        err = FSP_ERR_INVALID_ADDRESS;
        goto fail;
    }
    s_dvp_camera.frame_allocation = allocation;
    for (uint32_t i = 0; i < CAMERA_DUAL_DVP_FRAME_COUNT; i++) {
        dvp_camera->rotation_buffer.buffer[i] =
            (uint8_t *)aligned + i * CAMERA_DUAL_DVP_FRAME_BYTES;
    }
    dvp_camera->rotation_buffer.length = CAMERA_DUAL_DVP_FRAME_COUNT;
    /* OV7725 uses single-frame CEU operations rearmed by a task. */
    dvp_camera->rotation_buffer.single_frame = (dvp_model == CAMERA_MODEL_OV7725);

    err = Camera_BoardInitializeMIPI(&mipi_camera);
    if (err != FSP_SUCCESS) {
        goto fail;
    }
    /* Keep the validated full-frame VIN capture geometry. Crop only at
     * GLCDC scanout; the experimental VIN preclip caused a black panel. */
    /* Give the dual-preview path more bandwidth and a longer stable
     * read window. Keep explicit FPS requests and the validated PLL. */
    if (s_mipi_settings.fps == 0U &&
        s_mipi_settings.width == 1024U && s_mipi_settings.height == 600U) {
        err = OV5640_SetMIPIFrameLength(2104U);
        if (err != FSP_SUCCESS) goto fail;
    }
    err = cameraApplyFPS(&s_dvp_camera, &s_dvp_settings);
    if (err != FSP_SUCCESS) {
        goto fail;
    }
    err = cameraApplyFPS(&s_mipi_camera, &s_mipi_settings);
    if (err != FSP_SUCCESS) {
        printf("CAMERA_DUAL: MIPI FPS configure %u failed=%lu\r\n",
               (unsigned int)s_mipi_settings.fps, (unsigned long)err);
        goto fail;
    }
    CAMERA_STARTUP_PRINT("CAMERA_DUAL: MIPI clock target=%u (0=init PLL), theoretical=%.2f FPS\r\n",
           (unsigned int)s_mipi_settings.fps,
           (double)s_mipi_camera.configured_fps);
    /* Complete sensor stream-on before enabling continuous CEU interrupts. */
    CAMERA_STARTUP_PRINT("CAMERA_DUAL: starting MIPI capture\r\n");
    err = CameraStartCapture(mipi_camera, NULL);
    if (err != FSP_SUCCESS || CAMERA_STARTUP_TRACE) printf("CAMERA_DUAL: MIPI capture start result=%lu\r\n", (unsigned long)err);
    if (err != FSP_SUCCESS) {
        goto fail;
    }
    CAMERA_STARTUP_PRINT("CAMERA_DUAL: starting DVP capture (task-rearm=%u)\r\n",
           (unsigned int)dvp_camera->rotation_buffer.single_frame);
    /* Single-frame driver reports buffer[0] only when length is one. */
    err = CameraStartCapture(dvp_camera, dvp_model == CAMERA_MODEL_OV7725
                             ? dvp_camera->rotation_buffer.buffer[0] : NULL);
    if (err != FSP_SUCCESS || CAMERA_STARTUP_TRACE) printf("CAMERA_DUAL: DVP capture start result=%lu\r\n", (unsigned long)err);
    if (err != FSP_SUCCESS) {
        goto fail;
    }
    if (dvp_model == CAMERA_MODEL_OV7725) {
        if (s_dual_dvp_lock == NULL) {
            s_dual_dvp_lock = xSemaphoreCreateMutexStatic(&s_dual_dvp_lock_storage);
        }
        if (s_dual_dvp_lock == NULL) {
            err = FSP_ERR_OUT_OF_MEMORY;
            goto fail;
        }
        s_dual_dvp_latest = NULL;
        s_dual_dvp_stop = false;
        s_dual_dvp_error = FSP_SUCCESS;
        s_dual_dvp_worker_active = true;
        if (xTaskCreate(cameraDualDvpWorker, "Dual_DVP", 1024U, dvp_camera,
                        CAMERA_PREVIEW_TASK_PRIORITY, NULL) != pdPASS) {
            s_dual_dvp_worker_active = false;
            err = FSP_ERR_OUT_OF_MEMORY;
            goto fail;
        }
        CAMERA_STARTUP_PRINT("CAMERA_DUAL: OV7725 task-rearm worker started\r\n");
    }
    s_dvp_camera.capture_ready = true;
    s_mipi_camera.capture_ready = true;
    s_dual_started_at = xTaskGetTickCount();
    s_dual_running = true;
    *dvp = dvp_camera;
    *mipi = mipi_camera;
    return FSP_SUCCESS;

fail:
    {
        uint32_t cleanup = CameraDual_Stop();
        /* Retain resources after a failed stop; call CameraDual_Stop to retry. */
        return cleanup == FSP_SUCCESS ? err : cleanup;
    }
#else
    return FSP_ERR_UNSUPPORTED;
#endif
}

static uint32_t previewRun(Camera *camera, LCD_DeviceType *lcd)
{
    if (camera->interface != CAMERA_INTERFACE_DVP ||
        (camera->model != CAMERA_MODEL_OV5640 &&
         camera->model != CAMERA_MODEL_OV7725) ||
        camera->length > lcd->x_length || camera->width > lcd->y_length ||
        lcd->color_format != LCD_COLOR_FORMAT_RGB565 ||
        (uint32_t)camera->length * camera->width * 2U > CAMERA_PREVIEW_FRAME_BYTES) {
        return FSP_ERR_INVALID_ARGUMENT;
    }

    uint16_t x = (uint16_t)((lcd->x_length - camera->length) / 2U);
    uint16_t y = (uint16_t)((lcd->y_length - camera->width) / 2U);
    uint8_t *const buffers[2] = {s_capture_a, s_capture_b};
    uint8_t current = 0U;
    uint32_t err = FSP_SUCCESS;
    uint32_t frames = 0U;
    uint32_t ceu_start_count = 0U;
    uint32_t ceu_end_count = 0U;
    uint32_t copy_sum_ms = 0U;
    uint32_t copy_max_ms = 0U;
    bool old_single_frame = camera->rotation_buffer.single_frame;

    camera->rotation_buffer.single_frame = true;
    (void)CameraGetCaptureCnt(camera, &ceu_start_count);
    err = CameraStartCapture(camera, buffers[current]);
    if (err != FSP_SUCCESS) {
        camera->rotation_buffer.single_frame = old_single_frame;
        return err;
    }
    TickType_t begin = xTaskGetTickCount();
    TickType_t last_report = begin;
    s_dvp_camera.capture_ready = true;
    printf("CAMERA_TASK: HDMI A/B preview running, buffers=%p/%p\r\n",
           (void *)buffers[0], (void *)buffers[1]);

    while (!s_preview_stop_requested) {
        uint32_t ready = previewWaitForFrame(camera);
        if (s_preview_stop_requested) {
            err = FSP_SUCCESS;
            break;
        }
        if (ready != 1U) {
            err = ready == 0U ? FSP_ERR_TIMEOUT : ready;
            printf("CAMERA_TASK: frame wait error=%lu\r\n", (unsigned long)err);
            break;
        }

        const uint8_t *complete = camera->image_ready;
        if (complete != buffers[current]) {
            err = FSP_ERR_INVALID_DATA;
            printf("CAMERA_TASK: unexpected frame buffer %p, expected %p\r\n",
                   (const void *)complete, (void *)buffers[current]);
            break;
        }

        /* A snapshot copies this completed frame before CEU rearms the next
         * buffer. Both OV5640 and OV7725 use the same RGB565 frame layout. */
        cameraPreviewSnapshotCopy(complete);

        /* ISR finished writing A: start writing B while CPU reads A.
         * This task never gives a buffer back to CEU before bitmap copy
         * completes, preventing DMA from overwriting the in-use image. */
        uint8_t next = current ^ 1U;
        err = camera->model == CAMERA_MODEL_OV5640
            ? OV5640_DVP_CaptureNext(buffers[next])
            : OV7725_DVP_CaptureNext(buffers[next]);
        if (err != FSP_SUCCESS) {
            printf("CAMERA_TASK: CEU rearm error=%lu\r\n", (unsigned long)err);
            break;
        }
        err = previewWaitForLcd(lcd);
        if (s_preview_stop_requested) {
            err = FSP_SUCCESS;
            break;
        }
        if (err != FSP_SUCCESS) {
            printf("CAMERA_TASK: LCD idle error=%lu\r\n", (unsigned long)err);
            break;
        }

        TickType_t copy_start = xTaskGetTickCount();
        err = LCD_DrawBitmap(lcd, x, y, camera->length, camera->width, complete);
        uint32_t copy_ms = previewElapsedMs(copy_start);
        if (err != FSP_SUCCESS) {
            printf("CAMERA_TASK: bitmap error=%lu\r\n", (unsigned long)err);
            break;
        }
        err = previewPresentWithRetry(lcd);
        if (s_preview_stop_requested) {
            err = FSP_SUCCESS;
            break;
        }
        if (err != FSP_SUCCESS) {
            printf("CAMERA_TASK: present error=%lu\r\n", (unsigned long)err);
            break;
        }
        copy_sum_ms += copy_ms;
        if (copy_ms > copy_max_ms) {
            copy_max_ms = copy_ms;
        }
        frames++;
        current = next;

        if (CAMERA_PREVIEW_PERIODIC_LOG &&
            previewElapsedMs(last_report) >= CAMERA_PREVIEW_LOG_INTERVAL_MS) {
            uint32_t elapsed = previewElapsedMs(begin);
            float fps = elapsed ? 1000.0f * frames / elapsed : 0.0f;
            printf("CAMERA_TASK: frames=%lu elapsed=%lu ms FPS=%.2f copy avg=%.2f max=%lu ms\r\n",
                   (unsigned long)frames, (unsigned long)elapsed, (double)fps,
                   (double)copy_sum_ms / frames, (unsigned long)copy_max_ms);
            last_report = xTaskGetTickCount();
        }
    }

    (void)CameraGetCaptureCnt(camera, &ceu_end_count);
    uint32_t elapsed = previewElapsedMs(begin);
    float fps = elapsed ? 1000.0f * frames / elapsed : 0.0f;
    printf("CAMERA_TASK: stop frames=%lu elapsed=%lu ms FPS=%.2f CEU ends=%lu\r\n",
           (unsigned long)frames, (unsigned long)elapsed, (double)fps,
           (unsigned long)(ceu_end_count - ceu_start_count));
    /* The task owns all capture operations. Deinitialize closes CEU even
     * if the last single-frame callback already cleared its running flag. */
    camera->rotation_buffer.single_frame = old_single_frame;
    return err;
}

static void cameraPreviewTask(void *arg)
{
    (void)arg;
    Camera *camera = NULL;
    LCD_DeviceType *lcd = NULL;
    uint32_t err = FSP_SUCCESS;

    printf("CAMERA_TASK: startup\r\n");
    /* Residual resources must be cleaned by stop(), not reused by this task. */
    if (cameraPreviewHasResources()) {
        err = FSP_ERR_IN_USE;
        goto exit_task;
    }
    s_preview_resources_owned = true;
    void *allocation = pvPortMalloc(2U * CAMERA_PREVIEW_FRAME_BYTES +
                                   CAMERA_PREVIEW_FRAME_ALIGN - 1U);
    if (allocation == NULL) {
        err = FSP_ERR_OUT_OF_MEMORY;
        goto exit_task;
    }
    uintptr_t aligned = ((uintptr_t)allocation + CAMERA_PREVIEW_FRAME_ALIGN - 1U)
        & ~((uintptr_t)CAMERA_PREVIEW_FRAME_ALIGN - 1U);
    if (aligned < SDRAM_BASE_ADDR ||
        aligned > SDRAM_END_ADDR - 2U * CAMERA_PREVIEW_FRAME_BYTES) {
        vPortFree(allocation);
        err = FSP_ERR_INVALID_ADDRESS;
        goto exit_task;
    }
    /* The FreeRTOS SDRAM heap is uncached. Each VGA RGB565 frame is a
     * multiple of 64 bytes, so B is also aligned. */
    s_capture_allocation = allocation;
    s_capture_a = (uint8_t *)aligned;
    s_capture_b = s_capture_a + CAMERA_PREVIEW_FRAME_BYTES;

    err = cameraStartXclk();
    if (err != FSP_SUCCESS) {
        printf("CAMERA_TASK: XCLK error=%lu\r\n", (unsigned long)err);
        goto exit_task;
    }
    s_preview_xclk_open = true;

    err = Camera_BoardInitialize(s_preview_model, &camera);
    if (err != FSP_SUCCESS || camera == NULL) {
        printf("CAMERA_TASK: sensor init error=%lu\r\n", (unsigned long)err);
        goto exit_task;
    }

    err = cameraApplyFPS(&s_dvp_camera, &s_dvp_settings);
    if (err != FSP_SUCCESS) {
        goto exit_task;
    }
    lcd = LCD_BoardInitialize(LCD_STARTUP_TFP410);
    if (lcd == NULL) {
        printf("CAMERA_TASK: HDMI init failed\r\n");
        err = FSP_ERR_NOT_OPEN;
        goto exit_task;
    }
    s_preview_lcd = lcd;
    err = previewWaitForLcd(lcd);
    if (err != FSP_SUCCESS) {
        printf("CAMERA_TASK: HDMI initial idle error=%lu\r\n", (unsigned long)err);
        goto exit_task;
    }
    err = LCD_Fill(lcd, LCD_COLOR_RGB565_BLACK);
    if (err != FSP_SUCCESS) {
        printf("CAMERA_TASK: HDMI fill error=%lu\r\n", (unsigned long)err);
        goto exit_task;
    }
    if (err == FSP_SUCCESS) {
        err = previewPresentWithRetry(lcd);
    }
    if (err != FSP_SUCCESS) {
        printf("CAMERA_TASK: HDMI first present error=%lu\r\n", (unsigned long)err);
        goto exit_task;
    }
    if (!s_preview_stop_requested) {
        err = previewRun(camera, lcd);
        if (err != FSP_SUCCESS) {
            printf("CAMERA_TASK: preview ended, error=%lu\r\n", (unsigned long)err);
        }
    }

exit_task:
    /* Wake a pending snapshot even when sensor/HDMI initialization fails or
     * the preview is stopped before delivering a complete frame. */
    taskENTER_CRITICAL();
    if (s_preview_snapshot.state == CAMERA_SNAPSHOT_PENDING) {
        s_preview_snapshot.result = err == FSP_SUCCESS ? FSP_ERR_NOT_OPEN : err;
        s_preview_snapshot.state = CAMERA_SNAPSHOT_DONE;
    }
    taskEXIT_CRITICAL();
    if (s_preview_resources_owned) {
        uint32_t cleanup = cameraPreviewCleanupResources();
        if (cleanup != FSP_SUCCESS) {
            printf("CAMERA_TASK: cleanup error=%lu, resources retained\r\n",
                   (unsigned long)cleanup);
            if (err == FSP_SUCCESS) {
                err = cleanup;
            }
        }
        if (!cameraPreviewHasResources()) {
            s_preview_resources_owned = false;
        }
    }
    printf("CAMERA_TASK: exit, stack free=%lu words\r\n",
           (unsigned long)uxTaskGetStackHighWaterMark(NULL));

    taskENTER_CRITICAL();
    s_preview_last_error = err;
    s_preview_active = false;
    taskEXIT_CRITICAL();
    vTaskDelete(NULL);
}

bool CameraPreview_StartModel(CameraModelEnum model)
{
    if (model != CAMERA_MODEL_OV5640 && model != CAMERA_MODEL_OV7725) {
        s_preview_last_error = FSP_ERR_INVALID_ARGUMENT;
        return false;
    }
    taskENTER_CRITICAL();
    if (s_preview_active || s_dual_owned || s_mipi_only_owned ||
        cameraPreviewHasResources() ||
        s_mipi_camera.initialized || s_mipi_camera.owned_bus != NULL ||
        s_mipi_camera.frame_allocation != NULL ||
        s_preview_snapshot.state != CAMERA_SNAPSHOT_IDLE) {
        s_preview_last_error = FSP_ERR_IN_USE;
        taskEXIT_CRITICAL();
        return false;
    }
    s_preview_active = true;
    s_preview_stop_requested = false;
    s_preview_last_error = FSP_SUCCESS;
    s_preview_model = model;
    taskEXIT_CRITICAL();

    /* No FSP-generated thread instance is needed. The REPL task has priority
     * 2; this worker uses priority 3 and yields while waiting for CEU/LCD. */
    BaseType_t created = xTaskCreate(cameraPreviewTask, "Camera_Task",
                                    CAMERA_PREVIEW_STACK_WORDS, NULL,
                                    CAMERA_PREVIEW_TASK_PRIORITY, NULL);
    if (created != pdPASS) {
        taskENTER_CRITICAL();
        s_preview_last_error = FSP_ERR_OUT_OF_MEMORY;
        s_preview_active = false;
        taskEXIT_CRITICAL();
        return false;
    }
    return true;
}

bool CameraPreview_Start(void)
{
    return CameraPreview_StartModel(CAMERA_MODEL_OV5640);
}

uint32_t CameraPreview_Cleanup(void)
{
    if (s_preview_active || s_dual_owned || s_mipi_only_owned) {
        return FSP_ERR_IN_USE;
    }
    /* Never release resources acquired directly by other camera API users. */
    if (!s_preview_resources_owned) {
        return FSP_SUCCESS;
    }
    uint32_t err = cameraPreviewCleanupResources();
    if (!cameraPreviewHasResources()) {
        s_preview_resources_owned = false;
    }
    s_preview_last_error = err;
    return err;
}

void CameraPreview_RequestStop(void)
{
    s_preview_stop_requested = true;
}

bool CameraPreview_IsRunning(void)
{
    return s_preview_active;
}

CameraModelEnum CameraPreview_GetModel(void)
{
    return s_preview_model;
}

uint32_t CameraPreview_GetLastError(void)
{
    return s_preview_last_error;
}
