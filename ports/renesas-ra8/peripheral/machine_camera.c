/* MicroPython controls DVP HDMI preview, MIPI-only or dual capture.
 * The constructor does not start hardware. Board code owns all resources. */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "camera_board.h"
#include "camera/ov5640.h"
#include "FreeRTOS.h"
#include "modmachine.h"
#include "portable.h"
#include "task.h"
#include "py/mperrno.h"
#include "py/runtime.h"

#define CAMERA_FRAME_SDRAM_BASE_ADDR 0x68000000UL
#define CAMERA_FRAME_SDRAM_END_ADDR 0x6A000000UL
#define CAMERA_PREVIEW_SNAPSHOT_TIMEOUT_MS 5000U
#define CAMERA_STOP_TIMEOUT_MS 5000U

#if !MICROPY_ENABLE_FINALISER
#error "CameraFrame requires MicroPython GC finalisers"
#endif

typedef struct {
    mp_obj_base_t base;
    CameraModelEnum model;
} machine_camera_obj_t;

/* Frame metadata lives in the MicroPython GC heap, but image pixels are
 * owned by the FreeRTOS SDRAM heap. Never expose the live CEU/VIN ring. */
typedef struct _machine_camera_frame_obj_t machine_camera_frame_obj_t;
typedef struct _machine_camera_frame_storage_t {
    struct _machine_camera_frame_storage_t *next;
    struct _machine_camera_frame_storage_t *prev;
    machine_camera_frame_obj_t *owner;
} machine_camera_frame_storage_t;

struct _machine_camera_frame_obj_t {
    mp_obj_base_t base;
    machine_camera_frame_storage_t *storage;
    uint8_t *pixels;
    size_t length;
};

static const mp_obj_type_t machine_camera_frame_type;
/* The list nodes live OUTSIDE the MP heap. Linking Python objects to one
 * another would accidentally keep otherwise unreachable frames alive. */
static machine_camera_frame_storage_t *s_camera_frames;

static void machine_camera_frame_release_data(machine_camera_frame_obj_t *frame)
{
    machine_camera_frame_storage_t *storage = frame->storage;
    if (storage == NULL) {
        return;
    }
    if (storage->prev != NULL) {
        storage->prev->next = storage->next;
    } else {
        s_camera_frames = storage->next;
    }
    if (storage->next != NULL) {
        storage->next->prev = storage->prev;
    }
    frame->storage = NULL;
    frame->pixels = NULL;
    frame->length = 0U;
    vPortFree(storage);
}

/* Called before the MicroPython heap is reinitialised on a soft reset.
 * Stop using all old CameraFrame objects after the reset. */
void machine_camera_deinit_all(void)
{
    while (s_camera_frames != NULL) {
        machine_camera_frame_release_data(s_camera_frames->owner);
    }
}

static mp_obj_t machine_camera_frame_release(mp_obj_t self_in)
{
    machine_camera_frame_obj_t *frame = MP_OBJ_TO_PTR(self_in);
    machine_camera_frame_release_data(frame);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(machine_camera_frame_release_obj, machine_camera_frame_release);

static mp_obj_t machine_camera_frame_readinto(size_t n_args, const mp_obj_t *args)
{
    machine_camera_frame_obj_t *frame = MP_OBJ_TO_PTR(args[0]);
    if (frame->pixels == NULL) {
        mp_raise_OSError(MP_ENODEV);
    }
    mp_int_t offset = n_args == 3 ? mp_obj_get_int(args[2]) : 0;
    if (offset < 0) {
        mp_raise_ValueError(MP_ERROR_TEXT("negative frame offset"));
    }
    mp_buffer_info_t target;
    mp_get_buffer_raise(args[1], &target, MP_BUFFER_WRITE);
    size_t pos = (size_t)offset;
    if (pos >= frame->length) {
        return MP_OBJ_NEW_SMALL_INT(0);
    }
    size_t count = frame->length - pos;
    if (count > target.len) {
        count = target.len;
    }
    if (count != 0U) {
        memcpy(target.buf, frame->pixels + pos, count);
    }
    return mp_obj_new_int_from_uint(count);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(machine_camera_frame_readinto_obj, 2, 3,
    machine_camera_frame_readinto);

static mp_obj_t machine_camera_frame_size(mp_obj_t self_in)
{
    machine_camera_frame_obj_t *frame = MP_OBJ_TO_PTR(self_in);
    if (frame->pixels == NULL) {
        mp_raise_OSError(MP_ENODEV);
    }
    return mp_obj_new_int_from_uint(frame->length);
}
static MP_DEFINE_CONST_FUN_OBJ_1(machine_camera_frame_size_obj, machine_camera_frame_size);

static const mp_rom_map_elem_t machine_camera_frame_locals_dict_table[] = {
    { MP_ROM_QSTR(MP_QSTR___del__), MP_ROM_PTR(&machine_camera_frame_release_obj) },
    { MP_ROM_QSTR(MP_QSTR_readinto), MP_ROM_PTR(&machine_camera_frame_readinto_obj) },
    { MP_ROM_QSTR(MP_QSTR_release), MP_ROM_PTR(&machine_camera_frame_release_obj) },
    { MP_ROM_QSTR(MP_QSTR_size), MP_ROM_PTR(&machine_camera_frame_size_obj) },
};
static MP_DEFINE_CONST_DICT(machine_camera_frame_locals_dict,
    machine_camera_frame_locals_dict_table);

static MP_DEFINE_CONST_OBJ_TYPE(machine_camera_frame_type, MP_QSTR_CameraFrame,
    MP_TYPE_FLAG_NONE, locals_dict, &machine_camera_frame_locals_dict);

/* One controller owns the preview or dual-capture session.
 * Store the object statically so it survives MicroPython soft reset. */
static machine_camera_obj_t s_machine_camera;
static bool s_dual_mode;
static uint32_t s_dual_error;

static void machine_camera_check_error(uint32_t err)
{
    s_dual_error = err;
    if (err == FSP_SUCCESS) {
        return;
    }
    int error = MP_EIO;
    if (err == FSP_ERR_IN_USE) {
        error = MP_EBUSY;
    } else if (err == FSP_ERR_OUT_OF_MEMORY) {
        error = MP_ENOMEM;
    } else if (err == FSP_ERR_TIMEOUT) {
        error = MP_ETIMEDOUT;
    } else if (err == FSP_ERR_NOT_OPEN) {
        error = MP_ENODEV;
    } else if (err == FSP_ERR_UNSUPPORTED) {
        error = MP_EOPNOTSUPP;
    }
    mp_raise_OSError(error);
}

static mp_obj_t machine_camera_make_new(const mp_obj_type_t *type, size_t n_args,
    size_t n_kw, const mp_obj_t *args)
{
    mp_arg_check_num(n_args, n_kw, 0, 1, false);
    CameraModelEnum model = CAMERA_MODEL_OV5640;
    if (n_args == 1) {
        const char *name = mp_obj_str_get_str(args[0]);
        if (strcmp(name, "ov5640") == 0) {
            model = CAMERA_MODEL_OV5640;
        } else if (strcmp(name, "ov7725") == 0) {
            model = CAMERA_MODEL_OV7725;
        } else {
            mp_raise_ValueError(MP_ERROR_TEXT("invalid camera model"));
        }
    }
    /* One singleton controls the hardware; do not switch its sensor while
     * either preview or dual capture owns the camera peripherals. */
    if ((CameraPreview_IsRunning() && model != CameraPreview_GetModel()) ||
        (CameraDual_IsActive() && model != s_machine_camera.model) ||
        (CameraMIPI_IsActive() && model != CAMERA_MODEL_OV5640)) {
        mp_raise_OSError(MP_EBUSY);
    }
    s_machine_camera.base.type = type;
    s_machine_camera.model = model;
    return MP_OBJ_FROM_PTR(&s_machine_camera);
}

static mp_obj_t machine_camera_start(mp_obj_t self_in)
{
    machine_camera_obj_t *self = MP_OBJ_TO_PTR(self_in);
    if (CameraDual_IsActive() || CameraMIPI_IsActive()) {
        mp_raise_OSError(MP_EBUSY);
    }
    if (CameraPreview_IsRunning()) {
        return mp_const_false;
    }
    if (machine_lcd_is_initialized()) {
        mp_raise_OSError(MP_EBUSY);
    }
    s_dual_mode = false;
    if (!CameraPreview_StartModel(self->model)) {
        machine_camera_check_error(CameraPreview_GetLastError());
    }
    return mp_const_true;
}
static MP_DEFINE_CONST_FUN_OBJ_1(machine_camera_start_obj, machine_camera_start);

/* Diagnose OV5640 MIPI by itself, without CEU/DVP or HDMI initialization. */
static mp_obj_t machine_camera_start_mipi(mp_obj_t self_in)
{
    machine_camera_obj_t *self = MP_OBJ_TO_PTR(self_in);
    if (self->model != CAMERA_MODEL_OV5640) {
        mp_raise_OSError(MP_EOPNOTSUPP);
    }
    if (CameraMIPI_IsRunning()) {
        return mp_const_false;
    }
    s_dual_mode = true;
    if (CameraPreview_IsRunning() || CameraDual_IsActive() ||
        CameraMIPI_IsActive() || machine_lcd_is_initialized()) {
        machine_camera_check_error(FSP_ERR_IN_USE);
    }
    Camera *mipi = NULL;
    machine_camera_check_error(CameraMIPI_Start(&mipi));
    return mp_const_true;
}
static MP_DEFINE_CONST_FUN_OBJ_1(machine_camera_start_mipi_obj, machine_camera_start_mipi);

/* Keep preview start() compatible; dual capture does not initialize HDMI. */
static mp_obj_t machine_camera_start_dual(mp_obj_t self_in)
{
    machine_camera_obj_t *self = MP_OBJ_TO_PTR(self_in);
    if (CameraDual_IsRunning()) {
        return mp_const_false;
    }
    s_dual_mode = true;
    if (CameraPreview_IsRunning() || CameraDual_IsActive() ||
        CameraMIPI_IsActive()) {
        machine_camera_check_error(FSP_ERR_IN_USE);
    }
    Camera *dvp = NULL;
    Camera *mipi = NULL;
    machine_camera_check_error(CameraDual_StartModel(self->model, &dvp, &mipi));
    return mp_const_true;
}
static MP_DEFINE_CONST_FUN_OBJ_1(machine_camera_start_dual_obj, machine_camera_start_dual);

static mp_obj_t machine_camera_configure(size_t n_args, const mp_obj_t *args, mp_map_t *kw_args)
{
    enum { ARG_width, ARG_height, ARG_fps, ARG_interface, ARG_mirror };
    static const mp_arg_t allowed[] = {
        { MP_QSTR_width, MP_ARG_KW_ONLY | MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL} },
        { MP_QSTR_height, MP_ARG_KW_ONLY | MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL} },
        { MP_QSTR_fps, MP_ARG_KW_ONLY | MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL} },
        { MP_QSTR_interface, MP_ARG_KW_ONLY | MP_ARG_INT, {.u_int = CAMERA_INTERFACE_DVP} },
        { MP_QSTR_mirror, MP_ARG_KW_ONLY | MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL} },
    };
    mp_arg_val_t values[MP_ARRAY_SIZE(allowed)];
    mp_arg_parse_all(n_args - 1, args + 1, kw_args, MP_ARRAY_SIZE(allowed), allowed, values);
    mp_int_t interface = values[ARG_interface].u_int;
    if (interface != CAMERA_INTERFACE_DVP && interface != CAMERA_INTERFACE_MIPI_CSI) {
        mp_raise_ValueError(MP_ERROR_TEXT("invalid camera interface"));
    }
    machine_camera_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    (void)self; /* MIPI always uses OV5640, independently of the DVP model. */
    CameraBoardSettings settings;
    machine_camera_check_error(Camera_BoardGetSettings(interface, &settings));
    mp_int_t width = values[ARG_width].u_obj == MP_OBJ_NULL
        ? settings.width : mp_obj_get_int(values[ARG_width].u_obj);
    mp_int_t height = values[ARG_height].u_obj == MP_OBJ_NULL
        ? settings.height : mp_obj_get_int(values[ARG_height].u_obj);
    mp_int_t fps = values[ARG_fps].u_obj == MP_OBJ_NULL
        ? settings.fps : mp_obj_get_int(values[ARG_fps].u_obj);
    if (width < 1 || width > UINT16_MAX || height < 1 || height > UINT16_MAX ||
        fps < 0 || fps > UINT16_MAX) {
        mp_raise_ValueError(MP_ERROR_TEXT("invalid camera configuration"));
    }
    settings.width = width;
    settings.height = height;
    settings.fps = fps;
    if (values[ARG_mirror].u_obj != MP_OBJ_NULL) {
        settings.mirror = values[ARG_mirror].u_obj == mp_const_none ? 0U :
            (mp_obj_is_true(values[ARG_mirror].u_obj) ? 2U : 1U);
    }
    uint32_t err = Camera_BoardConfigure(interface, &settings);
    if (err == FSP_ERR_INVALID_SIZE) {
        mp_raise_ValueError(MP_ERROR_TEXT("unsupported camera size"));
    }
    machine_camera_check_error(err);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(machine_camera_configure_obj, 1, machine_camera_configure);

static mp_obj_t machine_camera_fps(size_t n_args, const mp_obj_t *args, mp_map_t *kw_args)
{
    enum { ARG_interface, ARG_measured, ARG_interval_ms };
    static const mp_arg_t allowed[] = {
        { MP_QSTR_interface, MP_ARG_INT, {.u_int = CAMERA_INTERFACE_DVP} },
        { MP_QSTR_measured, MP_ARG_KW_ONLY | MP_ARG_BOOL, {.u_bool = true} },
        { MP_QSTR_interval_ms, MP_ARG_KW_ONLY | MP_ARG_INT, {.u_int = 1000} },
    };
    mp_arg_val_t values[MP_ARRAY_SIZE(allowed)];
    mp_arg_parse_all(n_args - 1, args + 1, kw_args, MP_ARRAY_SIZE(allowed), allowed, values);
    mp_int_t interface = values[ARG_interface].u_int;
    mp_int_t interval = values[ARG_interval_ms].u_int;
    if ((interface != CAMERA_INTERFACE_DVP && interface != CAMERA_INTERFACE_MIPI_CSI) ||
        interval < 100 || interval > 10000) {
        mp_raise_ValueError(MP_ERROR_TEXT("invalid FPS query"));
    }
    float fps = 0;
    uint32_t err = values[ARG_measured].u_bool
        ? Camera_BoardMeasureFPS(interface, interval, &fps)
        : Camera_BoardGetConfiguredFPS(interface, &fps);
    machine_camera_check_error(err);
    return mp_obj_new_float(fps);
}
static MP_DEFINE_CONST_FUN_OBJ_KW(machine_camera_fps_obj, 1, machine_camera_fps);

static void machine_camera_status_put(mp_obj_t dict, qstr name, uint32_t value)
{
    mp_obj_dict_store(dict, MP_OBJ_NEW_QSTR(name), mp_obj_new_int_from_uint(value));
}

/* Snapshot the CSI/VIN hardware state without consuming a frame or altering
 * the live camera session. Intended for MIPI 0-FPS bring-up diagnostics. */
static mp_obj_t machine_camera_mipi_status(mp_obj_t self_in)
{
    (void)self_in;
    if (!CameraDual_IsRunning() && !CameraMIPI_IsRunning()) {
        mp_raise_OSError(MP_ENODEV);
    }
    OV5640_MIPIDiagnostics status = {0};
    machine_camera_check_error(OV5640_GetMIPIDiagnostics(&status));
    mp_obj_t result = mp_obj_new_dict(0);
    machine_camera_status_put(result, MP_QSTR_frames, status.frames);
    machine_camera_status_put(result, MP_QSTR_vin_notify, status.vin_notify);
    machine_camera_status_put(result, MP_QSTR_vin_error_irq, status.vin_error_irq);
    machine_camera_status_put(result, MP_QSTR_vin_fifo_overflow, status.vin_fifo_overflow);
    machine_camera_status_put(result, MP_QSTR_vin_preclip_h_err, status.vin_preclip_h_err);
    machine_camera_status_put(result, MP_QSTR_vin_preclip_v_err, status.vin_preclip_v_err);
    machine_camera_status_put(result, MP_QSTR_vin_axi_err, status.vin_axi_err);
    machine_camera_status_put(result, MP_QSTR_vin_resp_overflow, status.vin_resp_overflow);
    machine_camera_status_put(result, MP_QSTR_vin_mc, status.vin_mc);
    machine_camera_status_put(result, MP_QSTR_vin_fc, status.vin_fc);
    machine_camera_status_put(result, MP_QSTR_vin_ms, status.vin_ms);
    machine_camera_status_put(result, MP_QSTR_vin_ints, status.vin_ints);
    machine_camera_status_put(result, MP_QSTR_vin_lc, status.vin_lc);
    machine_camera_status_put(result, MP_QSTR_csi_mct3, status.csi_mct3);
    machine_camera_status_put(result, MP_QSTR_csi_rxst, status.csi_rxst);
    machine_camera_status_put(result, MP_QSTR_csi_vcst0, status.csi_vcst0);
    machine_camera_status_put(result, MP_QSTR_csi_dlst0, status.csi_dlst0);
    machine_camera_status_put(result, MP_QSTR_csi_dlst1, status.csi_dlst1);
    machine_camera_status_put(result, MP_QSTR_csi_pmst, status.csi_pmst);
    machine_camera_status_put(result, MP_QSTR_csi_mist, status.csi_mist);
    machine_camera_status_put(result, MP_QSTR_phy_mode, status.phy_mode);
    machine_camera_status_put(result, MP_QSTR_phy_power, status.phy_power);
    machine_camera_status_put(result, MP_QSTR_phy_status, status.phy_status);
    machine_camera_status_put(result, MP_QSTR_phy_enable, status.phy_enable);
    machine_camera_status_put(result, MP_QSTR_csi_rx_irq_mask, status.csi_rx_irq_mask);
    machine_camera_status_put(result, MP_QSTR_csi_lane_irq_mask0, status.csi_lane_irq_mask0);
    machine_camera_status_put(result, MP_QSTR_csi_frame_events, status.csi_events[0]);
    /* RX event indicates receiver activity, not a completed video frame. */
    machine_camera_status_put(result, MP_QSTR_csi_rx_active_events, status.csi_events[0]);
    machine_camera_status_put(result, MP_QSTR_csi_lane_events, status.csi_events[1]);
    machine_camera_status_put(result, MP_QSTR_csi_vc_events, status.csi_events[2]);
    return result;
}
static MP_DEFINE_CONST_FUN_OBJ_1(machine_camera_mipi_status_obj,
    machine_camera_mipi_status);

/* Explicit, synchronous HDMI frame presentation during a dual session.
 * These do not start a background display task or borrow live DMA memory. */
static mp_obj_t machine_camera_show(size_t n_args, const mp_obj_t *args)
{
    (void)args[0];
    mp_int_t interface = n_args == 2 ? mp_obj_get_int(args[1])
        : CAMERA_INTERFACE_MIPI_CSI;
    if (interface != CAMERA_INTERFACE_DVP &&
        interface != CAMERA_INTERFACE_MIPI_CSI) {
        mp_raise_ValueError(MP_ERROR_TEXT("invalid camera interface"));
    }
    if (!CameraDual_IsRunning() && !(CameraMIPI_IsRunning() && interface == CAMERA_INTERFACE_MIPI_CSI)) {
        mp_raise_OSError(MP_ENODEV);
    }
    if (machine_lcd_is_initialized()) {
        mp_raise_OSError(MP_EBUSY);
    }
    machine_camera_check_error(CameraDual_ShowFrame(interface));
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(machine_camera_show_obj, 1, 2,
    machine_camera_show);

static mp_obj_t machine_camera_show_dual(mp_obj_t self_in)
{
    (void)self_in;
    if (!CameraDual_IsRunning()) {
        mp_raise_OSError(MP_ENODEV);
    }
    if (machine_lcd_is_initialized()) {
        mp_raise_OSError(MP_EBUSY);
    }
    machine_camera_check_error(CameraDual_ShowBoth());
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(machine_camera_show_dual_obj,
    machine_camera_show_dual);

/* mirror(interface) reads the real register, mirror(interface, bool)
 * changes only its horizontal mirror bits and returns the readback. */
static mp_obj_t machine_camera_mirror(size_t n_args, const mp_obj_t *args)
{
    mp_int_t interface = mp_obj_get_int(args[1]);
    if (interface != CAMERA_INTERFACE_DVP && interface != CAMERA_INTERFACE_MIPI_CSI) {
        mp_raise_ValueError(MP_ERROR_TEXT("invalid camera interface"));
    }
    uint8_t value;
    machine_camera_check_error(Camera_BoardMirror((CameraInterfaceEnum)interface,
        n_args == 3, n_args == 3 && mp_obj_is_true(args[2]), &value));
    return mp_obj_new_int_from_uint(value);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(machine_camera_mirror_obj, 2, 3,
    machine_camera_mirror);

/* Without an interface, snapshot() returns one CameraFrame from single-camera
 * HDMI preview. With DVP/MIPI, retain the existing dual-mode tuple result.
 * Both paths own independent SDRAM copies, never the live DMA buffers. */
static mp_obj_t machine_camera_snapshot(size_t n_args, const mp_obj_t *args)
{
    bool single = n_args == 1;
    mp_int_t interface = CAMERA_INTERFACE_DVP;
    if (single) {
        if (!CameraPreview_IsRunning() || CameraDual_IsActive()) {
            mp_raise_OSError(MP_ENODEV);
        }
        machine_camera_obj_t *self = MP_OBJ_TO_PTR(args[0]);
        if (self->model != CameraPreview_GetModel()) {
            mp_raise_OSError(MP_EBUSY);
        }
    } else {
        interface = mp_obj_get_int(args[1]);
        if (interface != CAMERA_INTERFACE_DVP && interface != CAMERA_INTERFACE_MIPI_CSI) {
            mp_raise_ValueError(MP_ERROR_TEXT("invalid camera interface"));
        }
        s_dual_mode = true;
        if (!CameraDual_IsRunning() && !(CameraMIPI_IsRunning() && interface == CAMERA_INTERFACE_MIPI_CSI)) {
            machine_camera_check_error(FSP_ERR_NOT_OPEN);
        }
    }
    CameraBoardSettings settings;
    machine_camera_check_error(Camera_BoardGetSettings(interface, &settings));
    size_t width = settings.width;
    size_t height = settings.height;
    size_t bytes = width * height * 2U;
    /* Allocate the finalisable Python wrapper first, before RTOS memory.
     * No Python allocation or exception may intervene between allocating
     * RTOS memory and linking its owner into the live-frame list. */
    machine_camera_frame_obj_t *frame =
        mp_obj_malloc_with_finaliser(machine_camera_frame_obj_t, &machine_camera_frame_type);
    frame->storage = NULL;
    frame->pixels = NULL;
    frame->length = 0U;
    size_t allocation_bytes = sizeof(machine_camera_frame_storage_t) + bytes;
    machine_camera_frame_storage_t *storage = pvPortMalloc(allocation_bytes);
    if (storage == NULL) {
        machine_camera_check_error(FSP_ERR_OUT_OF_MEMORY);
    }
    /* Match the existing uncached SDRAM heap used for CEU/VIN frames. */
    uintptr_t address = (uintptr_t)storage;
    if (address < CAMERA_FRAME_SDRAM_BASE_ADDR ||
        address > CAMERA_FRAME_SDRAM_END_ADDR - allocation_bytes) {
        vPortFree(storage);
        machine_camera_check_error(FSP_ERR_INVALID_ADDRESS);
    }
    frame->storage = storage;
    frame->pixels = (uint8_t *)(storage + 1);
    frame->length = bytes;
    storage->owner = frame;
    storage->prev = NULL;
    storage->next = s_camera_frames;
    if (s_camera_frames != NULL) {
        s_camera_frames->prev = storage;
    }
    s_camera_frames = storage;
    uint32_t err = single
        ? CameraPreview_CopyFrame(frame->pixels, frame->length,
            CAMERA_PREVIEW_SNAPSHOT_TIMEOUT_MS)
        : CameraDual_CopyFrame((CameraInterfaceEnum)interface,
            frame->pixels, frame->length, 1000U);
    if (err != FSP_SUCCESS) {
        machine_camera_frame_release_data(frame);
        machine_camera_check_error(err);
    }
    if (single) {
        return MP_OBJ_FROM_PTR(frame);
    }
    mp_obj_t result[] = {
        MP_OBJ_FROM_PTR(frame), mp_obj_new_int_from_uint(width),
        mp_obj_new_int_from_uint(height),
        MP_OBJ_NEW_QSTR(MP_QSTR_RGB565),
    };
    return mp_obj_new_tuple(MP_ARRAY_SIZE(result), result);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(machine_camera_snapshot_obj, 1, 2,
    machine_camera_snapshot);

/* Used by both Camera.stop() and machine_deinit() on soft reset. Do not
 * raise a Python exception: the soft-reset path has already deinitialised
 * the VM. Retain hardware resources if a stop cannot complete safely. */
uint32_t machine_camera_stop_all(void)
{
    if (CameraDual_IsActive()) {
        return CameraDual_Stop();
    }
    if (CameraMIPI_IsActive()) {
        return CameraMIPI_Stop();
    }
    if (CameraPreview_IsRunning()) {
        CameraPreview_RequestStop();
        TickType_t begin = xTaskGetTickCount();
        while (CameraPreview_IsRunning()) {
            if ((uint32_t)(xTaskGetTickCount() - begin) * portTICK_PERIOD_MS >=
                CAMERA_STOP_TIMEOUT_MS) {
                return FSP_ERR_TIMEOUT;
            }
            vTaskDelay(pdMS_TO_TICKS(10U));
        }
    }
    return CameraPreview_Cleanup();
}

static mp_obj_t machine_camera_stop(mp_obj_t self_in)
{
    (void)self_in;
    if (CameraDual_IsActive() || CameraMIPI_IsActive()) {
        s_dual_mode = true;
    }
    machine_camera_check_error(machine_camera_stop_all());
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(machine_camera_stop_obj, machine_camera_stop);

static mp_obj_t machine_camera_is_running(mp_obj_t self_in)
{
    (void)self_in;
    return mp_obj_new_bool(CameraPreview_IsRunning() || CameraDual_IsRunning() ||
        CameraMIPI_IsRunning());
}
static MP_DEFINE_CONST_FUN_OBJ_1(machine_camera_is_running_obj, machine_camera_is_running);

static mp_obj_t machine_camera_last_error(mp_obj_t self_in)
{
    (void)self_in;
    return mp_obj_new_int_from_uint(s_dual_mode ? s_dual_error : CameraPreview_GetLastError());
}
static MP_DEFINE_CONST_FUN_OBJ_1(machine_camera_last_error_obj, machine_camera_last_error);

/* init() starts preview; deinit() stops either mode and releases resources.
 * Keep both aliases for users familiar with other machine peripherals. */
static const mp_rom_map_elem_t machine_camera_locals_dict_table[] = {
    { MP_ROM_QSTR(MP_QSTR_DVP), MP_ROM_INT(CAMERA_INTERFACE_DVP) },
    { MP_ROM_QSTR(MP_QSTR_MIPI), MP_ROM_INT(CAMERA_INTERFACE_MIPI_CSI) },
    { MP_ROM_QSTR(MP_QSTR_configure), MP_ROM_PTR(&machine_camera_configure_obj) },
    { MP_ROM_QSTR(MP_QSTR_deinit), MP_ROM_PTR(&machine_camera_stop_obj) },
    { MP_ROM_QSTR(MP_QSTR_fps), MP_ROM_PTR(&machine_camera_fps_obj) },
    { MP_ROM_QSTR(MP_QSTR_init), MP_ROM_PTR(&machine_camera_start_obj) },
    { MP_ROM_QSTR(MP_QSTR_is_running), MP_ROM_PTR(&machine_camera_is_running_obj) },
    { MP_ROM_QSTR(MP_QSTR_last_error), MP_ROM_PTR(&machine_camera_last_error_obj) },
    { MP_ROM_QSTR(MP_QSTR_mipi_status), MP_ROM_PTR(&machine_camera_mipi_status_obj) },
    { MP_ROM_QSTR(MP_QSTR_mirror), MP_ROM_PTR(&machine_camera_mirror_obj) },
    { MP_ROM_QSTR(MP_QSTR_snapshot), MP_ROM_PTR(&machine_camera_snapshot_obj) },
    { MP_ROM_QSTR(MP_QSTR_show), MP_ROM_PTR(&machine_camera_show_obj) },
    { MP_ROM_QSTR(MP_QSTR_show_dual), MP_ROM_PTR(&machine_camera_show_dual_obj) },
    { MP_ROM_QSTR(MP_QSTR_start), MP_ROM_PTR(&machine_camera_start_obj) },
    { MP_ROM_QSTR(MP_QSTR_start_dual), MP_ROM_PTR(&machine_camera_start_dual_obj) },
    { MP_ROM_QSTR(MP_QSTR_start_mipi), MP_ROM_PTR(&machine_camera_start_mipi_obj) },
    { MP_ROM_QSTR(MP_QSTR_stop), MP_ROM_PTR(&machine_camera_stop_obj) },
};
static MP_DEFINE_CONST_DICT(machine_camera_locals_dict, machine_camera_locals_dict_table);

MP_DEFINE_CONST_OBJ_TYPE(machine_camera_type, MP_QSTR_Camera, MP_TYPE_FLAG_NONE,
    make_new, machine_camera_make_new, locals_dict, &machine_camera_locals_dict);
