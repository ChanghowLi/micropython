#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <math.h>
#include <stdio.h>
typedef uint32_t fsp_err_t;
typedef int CameraInterfaceEnum;
#define CAMERA_DVP_FREQ_LIMIT 125000000U
#define CAMERA_INTERFACE_DVP 0
#define CAMERA_INTERFACE_MIPI_CSI 1
#define FSP_ERR_INVALID_ARGUMENT 1
#define FSP_ERR_INVALID_DATA 2
#define FSP_ERR_IN_USE 3
#define FSP_ERR_UNSUPPORTED 4
#define FSP_SUCCESS 0
#define OV5640_DVP_XCLK_HZ 12000000U
#define OV5640_MIPI_XCLK_HZ 24000000U
#define OV5640_LOGD(...) ((void)0)
#define OV5640_LOGE(...) ((void)0)
#define OV5640_LOGI(...) ((void)0)
#define OV5640_LOGW(...) ((void)0)
#define UNLIKE_RETURN(v, t, ...) do { if ((v) != (t)) return (v); } while (0)
#define IIC_READ_CHECK(r, p) (*(p) = 0)
#define IIC_WRITE_CHECK(r, v) (++writes)
struct OV5640_ClockConfig { uint8_t reg3034, reg3035, reg3036, reg3037, reg3108, reg4837; };
static bool s_vin_capture_start, s_ceu_capture_start;
static uint16_t s_vin_current_fps;
static unsigned writes, selects;
static uint16_t hts = 1000, vts = 1000;
static uint32_t OV5640_GetOutputSize(uint16_t *h, uint16_t *v) { *h = hts; *v = vts; return 0; }
static bool selectDVPClock(uint32_t s, struct OV5640_ClockConfig *c) { (void)s; (void)c; ++selects; return false; }
static bool selectMIPIClock(uint32_t s, struct OV5640_ClockConfig *c, uint32_t *min, uint32_t *max) { (void)s; (void)c; ++selects; *min=100; *max=100000000; return false; }
static bool readClockConfig(struct OV5640_ClockConfig *c) { (void)c; return false; }
static bool calcSysclk(const struct OV5640_ClockConfig *c, uint32_t x, uint32_t *v, uint32_t *s) { (void)c; (void)x; (void)v; (void)s; return false; }
/* PRODUCTION_FUNCTION */
int main(void) {
    uint16_t actual = 123;
    assert(OV5640_SetFPS(CAMERA_INTERFACE_MIPI_CSI, 1, &actual, false) == FSP_ERR_UNSUPPORTED);
    assert(selects == 1 && writes == 0 && actual == 123);
    selects = 0;
    s_vin_capture_start = true;
    assert(OV5640_SetFPS(CAMERA_INTERFACE_MIPI_CSI, 30, NULL, false) == FSP_ERR_IN_USE);
    s_ceu_capture_start = true;
    assert(OV5640_SetFPS(CAMERA_INTERFACE_DVP, 30, NULL, false) == FSP_ERR_IN_USE);
    s_ceu_capture_start = false;
    hts = 0;
    assert(OV5640_SetFPS(CAMERA_INTERFACE_DVP, 30, NULL, false) == FSP_ERR_INVALID_DATA);
    hts = vts = UINT16_MAX;
    assert(OV5640_SetFPS(CAMERA_INTERFACE_DVP, UINT16_MAX, NULL, false) == FSP_ERR_UNSUPPORTED);
    assert(selects == 0 && writes == 0);
    puts("camera FPS rejection tests passed");
    return 0;
}
