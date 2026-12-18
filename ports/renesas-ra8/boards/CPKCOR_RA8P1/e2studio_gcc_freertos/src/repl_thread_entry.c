#include <stdbool.h>
#include <stdio.h>

#include "console.h"
#include "modmachine.h"
#include "mram_dev.h"
#include "nor_flash.h"
#include "nor_flash_dev.h"
#include "repl_thread.h"
#include "rtc.h"
#include "sd.h"
#include "lcd_board.h"
#include "camera_board.h"
#include "perf_counter/perf_counter.h"
#include "SEGGER_RTT/SEGGER_RTT.h"
#include "test/test.h"
#include "utils/log.h"

#include "py/builtin.h"
#include "py/bc.h"
#include "py/compile.h"
#include "py/mphal.h"
#include "py/runtime.h"
#include "py/repl.h"
#include "py/gc.h"
#include "py/mperrno.h"
#include "shared/runtime/gchelper.h"
#include "shared/runtime/pyexec.h"
#include "py/cstack.h"

#define TAG __FUNCTION__

/* Manual preview by default: `import camera; camera.start()` from REPL.
 * Set to 1 only when automatic camera startup is specifically desired. */
#ifndef CAMERA_PREVIEW_AUTOSTART
#define CAMERA_PREVIEW_AUTOSTART 0
#endif

/* Keep the original board-camera startup test available but disabled:
 * it contains an infinite preview loop and would block the REPL. */
#ifndef CAMERA_PREVIEW_RUN_LEGACY_TEST
#define CAMERA_PREVIEW_RUN_LEGACY_TEST 0
#endif
#ifndef CAMERA_MIPI_C_STARTUP_TEST
#define CAMERA_MIPI_C_STARTUP_TEST 0
#endif

/* Keep successful boot quiet; retain all failure messages and the REPL.
 * Set to 1 when the boot addresses/mount messages are needed for debugging. */
#ifndef MPY_BOOT_VERBOSE
#define MPY_BOOT_VERBOSE 0
#endif

static bool s_load_script_failed = false;
static char s_mp_heap[MICROPY_HEAP_SIZE];

static int load_auto_exec_script(void);

void repl_thread_entry(void *pvParameters)
{
    bool mram_mounted;
    bool nor_flash_mounted;
    int result;
    uint32_t nor_flash_result;

    FSP_PARAMETER_NOT_USED(pvParameters);

    perfc_init(false);
#if CONSOLE_CFG_USE_RTT == 0
    SEGGER_RTT_Init();
#endif
    CONSOLE_Init();
    LOG_Reset();

    /* Clean screen */
    puts("\x1b[2J\x1b[H");
    puts("\x1B[0m");

#if MPY_BOOT_VERBOSE
    LOG_I("MicroPython", "Starting MicroPython on CPKCOR-RA8P1...");
#if LOG_CFG_EN_SEGGER_RTT
    printf("_SEGGER_RTT address: 0x%p\r\n", &_SEGGER_RTT);
#endif
#endif
    RTC_Init();
    R_RSIP_Open(g_rsip.p_ctrl, g_rsip.p_cfg);
    R_MRAM_Open(g_mram0.p_ctrl, g_mram0.p_cfg);
    nor_flash_result = NorFlash_Init();
    if (nor_flash_result != 0) {
        printf("MPY: NOR flash initialization failed (0x%08lX).\r\n", nor_flash_result);
        printf("Maybe your board using W35N01JW, we not support it yet. /flash will not be mount.\r\n");
    }

    /* WARN: This test will erase whole chip. Don't enable it unless there's some problems */
#if TEST_EN_NOR_FLASH
    if (nor_flash_result == 0) {
        TestNorFlash(NORFLASH_MAP_START_ADDR, NORFLASH_SIZE);
    }
#endif

    /* WARN: This test will erase /mram. Don't enable it unless there's some problems */
#if TEST_EN_MRAM
    TestMRAM(0x020F0000, 0x10000);
#endif

    /* WARN: This test overwrites the whole external AT24C02 EEPROM. */
#if TEST_EN_I2C
    TestI2C();
#endif

    /* WARN: This test will erase SD Card file system info. Don't enable it unless there's some problems */
#if TEST_EN_SD
    SD_Init();
    R_BSP_SoftwareDelay(500, BSP_DELAY_UNITS_MILLISECONDS);
    if (SD_IsInsert() == 0) {
    	printf("Wait SD Card insert");
    	R_BSP_SoftwareDelay(1, BSP_DELAY_UNITS_SECONDS);
    	while (SD_IsInsert() == 0) {
    		printf(".");
    		R_BSP_SoftwareDelay(1, BSP_DELAY_UNITS_SECONDS);
    	}
    }
    printf("\r\nDetect SD Card insert\r\n");
    SD_InitMedia();
    TestSD();
#endif

#if TEST_EN_LCD
    LCD_DeviceType *lcd = LCD_BoardInitialize(LCD_STARTUP_MODE);
    if (lcd != NULL && LCD_STARTUP_MODE != LCD_STARTUP_TFP410) {
        TestLCD(lcd);
    }
#endif

#if CAMERA_MIPI_C_STARTUP_TEST && TEST_EN_CAMERA
    TestCameraMIPIOriginal();
#elif CAMERA_PREVIEW_AUTOSTART
    if (!CameraPreview_Start()) {
        printf("CAMERA_TASK: task creation failed; continuing to MicroPython REPL\r\n");
    }
#elif CAMERA_PREVIEW_RUN_LEGACY_TEST && TEST_EN_CAMERA
    TestCameraStartup();
#endif

soft_reset:
    /* 必须小于 FreeRTOS 分配的栈大小，当前：0x4000 */
    mp_cstack_init_with_sp_here(0x3000);

#if MICROPY_ENABLE_GC
    gc_init(s_mp_heap, s_mp_heap + sizeof(s_mp_heap));
#endif
    mp_init();
    machine_init();

    nor_flash_mounted = false;
    if (nor_flash_result == 0) {
        result = NorFlashDev_Mount();
        if (result == 0) {
            nor_flash_mounted = true;
#if MPY_BOOT_VERBOSE
            printf("MPY: NOR LittleFS mounted at /flash.\r\n");
#endif
        }
        else {
            printf("MPY: failed to mount NOR LittleFS at /flash (error %d).\r\n", result);
        }
    }

    result = MRAM_DEV_Mount();
    if (result == 0) {
        mram_mounted = true;
#if MPY_BOOT_VERBOSE
        printf("MRAM LittleFS mounted at /mram\r\n");
#endif
    }
    else {
        mram_mounted = false;
        printf("MRAM LittleFS mounted failed: %d\r\n", result);
    }

#if MICROPY_ENABLE_COMPILER
    if (mram_mounted) {
        if (s_load_script_failed) {
            s_load_script_failed = false;
            printf("Auto skip loading script due to previous error\r\n");
        }
        else {
            result = load_auto_exec_script();
            if (result) {
                goto handle_auto_exec_err;
            }
        }
    }

    while (1) {
        if (pyexec_mode_kind == PYEXEC_MODE_RAW_REPL) {
            result = pyexec_raw_repl();
            switch (result) {
            case 0:
                LOG_I(TAG, "Raw REPL normal exit, change to Friendly REPL");
                break;
            case PYEXEC_FORCED_EXIT:
                LOG_W(TAG, "Raw REPL forced exit");
                break;
            default:
                LOG_W(TAG, "Raw REPL unexpect exit, code: 0x%X", result);
                break;
            }
        }
        else {
            result = pyexec_friendly_repl();
            switch (result) {
            case 0:
                LOG_I(TAG, "Friendly REPL normal exit, change to Raw REPL");
                break;
            case PYEXEC_FORCED_EXIT:
                LOG_W(TAG, "Friendly REPL forced exit");
                break;
            default:
                LOG_W(TAG, "Friendly REPL unexpect exit, code: 0x%X", result);
                break;
            }
        }
        
        if (result != 0) {
            break;
        }
    }
#else
    pyexec_frozen_module("frozentest.py", false);
#endif

handle_auto_exec_err:
    mp_printf(&mp_plat_print, "MPY: soft reboot\n");
    if (nor_flash_mounted) {
        result = NorFlashDev_Unmount();
        if (result != 0) {
            printf("MPY: failed to unmount NOR LittleFS at /flash (error %d).\r\n", result);
        }
    }
    if (mram_mounted) {
        result = MRAM_DEV_Unmount();
        if (result) {
            printf("MRAM unmount failed: %d\r\n", result);
        }
    }
    mp_deinit();
    machine_deinit();
    LOG_W(TAG, "Soft reset");
    goto soft_reset;
}

/* FSP initial callbacks; the LCD driver installs its callbacks during initialization. */
void GLCDC_Callback(display_callback_args_t *p_args)
{
    FSP_PARAMETER_NOT_USED(p_args);
}

void MIPI_DSI_Callback(mipi_dsi_callback_args_t *p_args)
{
    FSP_PARAMETER_NOT_USED(p_args);
}

#if LOG_CFG_EN_TIMESTAMP
void LOG_GetTime(uint32_t *s, uint32_t *ms)
{
    TickType_t t;

    if (__get_IPSR() == 0) {
        t = xTaskGetTickCount();
    } else {
        t = xTaskGetTickCountFromISR();
    }
    *s  = (uint32_t)(t / 1000);
    *ms = (uint32_t)(t % 1000);
}
#endif

/* MicroPython dependencies */
#if 0
mp_lexer_t *mp_lexer_new_from_file(qstr filename)
{
    mp_raise_OSError(MP_ENOENT);

    return NULL;
}

mp_import_stat_t mp_import_stat(const char *path)
{
    return MP_IMPORT_STAT_NO_EXIST;
}
#endif

#if 0
mp_obj_t mp_builtin_open(size_t n_args, const mp_obj_t *args, mp_map_t *kwargs) 
{
    return mp_const_none;
}
MP_DEFINE_CONST_FUN_OBJ_KW(mp_builtin_open_obj, 1, mp_builtin_open);
#endif

void nlr_jump_fail(void *val)
{
    LOG_E(TAG, "NLR jump failed, val: 0x%p", val);

#if MICROPY_STACK_CHECK
    volatile int sp_dummy;
    LOG_E(TAG, "C stack: top=0x%p SP=0x%p usage=%u limit=%u", MP_STATE_THREAD(stack_top), &sp_dummy, mp_cstack_usage(), MP_STATE_THREAD(stack_limit));
#endif

    if (val != NULL) {
        mp_obj_print_exception(&mp_plat_print, MP_OBJ_FROM_PTR(val));
    }

    TaskHandle_t task = xTaskGetCurrentTaskHandle();
    LOG_E(TAG, "Task: %s, stack free: %lu words", pcTaskGetName(task), uxTaskGetStackHighWaterMark(task));

    while (1) {}
}

void __attribute__((noreturn)) __fatal_error(const char *msg)
{
    LOG_E(TAG, msg);

    while (1) {}
}


#if MICROPY_ENABLE_GC
void gc_collect(void) 
{
    gc_collect_start();
    gc_helper_collect_regs_and_stack();
    gc_collect_end();
}
#endif

/*
 * Conservative GC scans every word of the active C stack, including unused
 * compiler stack-frame slots.  Initialise the space for a new VM frame
 * before that frame becomes active.  A stale heap address in an unused slot
 * must not be confused with an intentionally retained Python object.
 *
 * The current GCC -O2 VM frame is 136 bytes.  Clear 256 bytes to cover it
 * with headroom, only on the FreeRTOS thread's PSP and only when at least
 * 512 bytes remain above PSPLIM (including interrupt/context headroom).
 * Reserve the space by moving SP before touching it, so asynchronous
 * exception stacking cannot overlap the stores.  Restore SP before the
 * tail branch; r0/r1 (arguments), LR and all callee-saved registers survive.
 * No live stack words are cleared and the GC root scan is unchanged.
 */
#define RA8_VM_STACK_CLEAR_BYTES 256
#define RA8_VM_STACK_MIN_FREE_BYTES 512

__attribute__((naked, noinline))
mp_vm_return_kind_t mp_execute_bytecode(
    mp_code_state_t *code_state __attribute__((unused)),
    mp_obj_t inject_exc __attribute__((unused)))
{
    __asm volatile (
        "mrs r2, ipsr\n"
        "cmp r2, #0\n"
        "bne 2f\n"
        "mrs r2, control\n"
        "tst r2, #2\n"
        "beq 2f\n"
        "mrs r2, psplim\n"
        "cbz r2, 2f\n"
        "sub.w r3, sp, #" MP_STRINGIFY(RA8_VM_STACK_MIN_FREE_BYTES) "\n"
        "cmp r3, r2\n"
        "blo 2f\n"
        "mov r12, sp\n"
        "sub sp, #" MP_STRINGIFY(RA8_VM_STACK_CLEAR_BYTES) "\n"
        "mov r2, sp\n"
        "movs r3, #0\n"
        "1:\n"
        "str r3, [r2], #4\n"
        "cmp r2, r12\n"
        "blo 1b\n"
        "add sp, #" MP_STRINGIFY(RA8_VM_STACK_CLEAR_BYTES) "\n"
        "2:\n"
        "b.w ra8_mp_execute_bytecode\n"
    );
}

static int load_auto_exec_script(void)
{
    int result = pyexec_file_if_exists("/mram/boot.py");
    if (result & PYEXEC_FORCED_EXIT) {
        s_load_script_failed = true;
        return result;
    }

    if ((result != 0) && (pyexec_mode_kind == PYEXEC_MODE_FRIENDLY_REPL)) {
        result = pyexec_file_if_exists("/mram/main.py");
        if (result & PYEXEC_FORCED_EXIT) {
            s_load_script_failed = true;
            return result;
        }
    }

    s_load_script_failed = false;

    return 0;
}
