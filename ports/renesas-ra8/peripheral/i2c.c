#include "i2c.h"
#include <stdio.h>
#include "bsp_api.h"
#include "hal_data.h"
#include "r_iic_master.h"
#include "r_sci_b_i2c.h"

/* Board IIC0 is shared by the camera and TFP410. Other IIC0 objects
 * reserve the controller exclusively before changing pins or opening FSP. */
static i2c_t s_board_i2c = {.instance = &g_i2c_master0};
/* Board SCCB diagnostic: keep Python-owned I2C instances unchanged. */
static iic_master_extended_cfg_t s_board_iic_extend;
static i2c_t *s_iic0_owner;
static bool s_iic0_explicit_claim;
static uint32_t s_board_users;
#if BSP_CFG_RTOS == 2
static SemaphoreHandle_t s_board_lock;
static StaticSemaphore_t s_board_lock_storage;
#endif

static uint32_t i2c_claim(i2c_t *i2c, bool explicit_claim)
{
    if (i2c == NULL || i2c->instance == NULL) {
        return FSP_ERR_ASSERTION;
    }
    if (i2c->instance->p_ctrl != g_i2c_master0.p_ctrl) {
        return FSP_SUCCESS;
    }
    FSP_CRITICAL_SECTION_DEFINE;
    FSP_CRITICAL_SECTION_ENTER;
    bool busy = s_iic0_owner != NULL && s_iic0_owner != i2c;
    if (!busy) {
        s_iic0_owner = i2c;
        s_iic0_explicit_claim |= explicit_claim;
    }
    FSP_CRITICAL_SECTION_EXIT;
    return busy ? FSP_ERR_IN_USE : FSP_SUCCESS;
}

uint32_t IIC_Claim(i2c_t *i2c)
{
    return i2c_claim(i2c, true);
}

void IIC_Unclaim(i2c_t *i2c)
{
    FSP_CRITICAL_SECTION_DEFINE;
    FSP_CRITICAL_SECTION_ENTER;
    if (s_iic0_owner == i2c && i2c != NULL && !i2c->opened) {
        s_iic0_owner = NULL;
        s_iic0_explicit_claim = false;
    }
    FSP_CRITICAL_SECTION_EXIT;
}

static void i2c_unclaim_implicit(i2c_t *i2c)
{
    FSP_CRITICAL_SECTION_DEFINE;
    FSP_CRITICAL_SECTION_ENTER;
    if (s_iic0_owner == i2c && !s_iic0_explicit_claim && !i2c->opened) {
        s_iic0_owner = NULL;
    }
    FSP_CRITICAL_SECTION_EXIT;
}

static uint32_t i2c_board_lock(void)
{
#if BSP_CFG_RTOS == 2
    /* Mutex: serialize board IIC0 users with priority inheritance.
     * Creation is serialized; the object persists across client lifetimes. */
    FSP_CRITICAL_SECTION_DEFINE;
    FSP_CRITICAL_SECTION_ENTER;
    if (s_board_lock == NULL) {
        s_board_lock = xSemaphoreCreateMutexStatic(&s_board_lock_storage);
    }
    FSP_CRITICAL_SECTION_EXIT;
    if (s_board_lock == NULL) {
        return FSP_ERR_OUT_OF_MEMORY;
    }
    TickType_t ticks = (TickType_t)(((uint64_t)I2C_DEFAULT_TIMEOUT_US * configTICK_RATE_HZ + 999999ULL) / 1000000ULL);
    if (ticks == 0U) {
        ticks = 1U;
    }
    if (xSemaphoreTake(s_board_lock, ticks) != pdTRUE) {
        printf("IIC0: board mutex timeout (%lu ticks)\r\n", (unsigned long)ticks);
        return FSP_ERR_TIMEOUT;
    }
#endif
    return FSP_SUCCESS;
}

static void i2c_board_unlock(void)
{
#if BSP_CFG_RTOS == 2
    (void)xSemaphoreGive(s_board_lock);
#endif
}

/* Each Python IIC/SCI-I2C instance has its own transfer mutex. A transfer
 * ending without STOP keeps ownership until the same task completes it. */
static uint32_t i2c_transfer_lock(i2c_t *i2c)
{
#if BSP_CFG_RTOS == 2
    if (i2c == NULL) {
        return FSP_ERR_ASSERTION;
    }
    if (i2c->transfer_mutex == NULL) {
        return FSP_ERR_NOT_OPEN;
    }

    TaskHandle_t current = xTaskGetCurrentTaskHandle();
    taskENTER_CRITICAL();
    bool already_owned = i2c->transfer_owner == current;
    taskEXIT_CRITICAL();
    if (already_owned) {
        return FSP_SUCCESS;
    }

    uint32_t timeout_us = i2c->timeout_us ? i2c->timeout_us : I2C_DEFAULT_TIMEOUT_US;
    TickType_t ticks = (TickType_t)(((uint64_t)timeout_us * configTICK_RATE_HZ + 999999ULL) / 1000000ULL);
    if (ticks == 0U) {
        ticks = 1U;
    }
    if (xSemaphoreTake(i2c->transfer_mutex, ticks) != pdTRUE) {
        return FSP_ERR_TIMEOUT;
    }
    taskENTER_CRITICAL();
    i2c->transfer_owner = current;
    taskEXIT_CRITICAL();
#else
    (void)i2c;
#endif
    return FSP_SUCCESS;
}

static void i2c_transfer_unlock(i2c_t *i2c)
{
#if BSP_CFG_RTOS == 2
    taskENTER_CRITICAL();
    i2c->transfer_owner = NULL;
    taskEXIT_CRITICAL();
    (void)xSemaphoreGive(i2c->transfer_mutex);
#else
    (void)i2c;
#endif
}

uint32_t IIC_BoardAcquire(i2c_t **bus)
{
    if (bus == NULL) {
        return FSP_ERR_INVALID_ARGUMENT;
    }
    *bus = NULL;
    uint32_t err = i2c_board_lock();
    if (err != FSP_SUCCESS) {
        printf("IIC0: board acquire lock failed, err=%lu\r\n", (unsigned long)err);
        return err;
    }
    if (s_board_users == UINT32_MAX) {
        i2c_board_unlock();
        return FSP_ERR_IN_USE;
    }
    if (s_board_users == 0U) {
        err = IIC_Claim(&s_board_i2c);
        if (err == FSP_SUCCESS) {
            uint32_t options = IOPORT_CFG_PERIPHERAL_PIN | IOPORT_CFG_NMOS_ENABLE
                | IOPORT_CFG_DRIVE_MID | IOPORT_PERIPHERAL_IIC;
            err = R_IOPORT_PinCfg(g_ioport.p_ctrl, BSP_IO_PORT_04_PIN_10, options);
            if (err == FSP_SUCCESS) {
                err = R_IOPORT_PinCfg(g_ioport.p_ctrl, BSP_IO_PORT_04_PIN_09, options);
            }
            if (err == FSP_SUCCESS) {
                err = IIC_Init(&s_board_i2c);
            }
            if (err != FSP_SUCCESS) {
                IIC_Unclaim(&s_board_i2c);
            }
        }
    }
    if (err == FSP_SUCCESS) {
        ++s_board_users;
        *bus = &s_board_i2c;
    }
    i2c_board_unlock();
    return err;
}

uint32_t IIC_BoardRelease(i2c_t *bus)
{
    if (bus != &s_board_i2c) {
        return FSP_ERR_INVALID_ARGUMENT;
    }
    uint32_t err = i2c_board_lock();
    if (err != FSP_SUCCESS) {
        return err;
    }
    if (s_board_users == 0U) {
        err = FSP_ERR_NOT_OPEN;
    } else if (s_board_users > 1U) {
        --s_board_users;
    } else {
        /* Keep the reservation until close succeeds. A failed close can be retried. */
        err = bus->instance->p_api->close(bus->instance->p_ctrl);
        if (err == FSP_SUCCESS) {
            bus->opened = false;
            bus->event = (i2c_master_event_t)0;
            s_board_users = 0U;
            IIC_Unclaim(bus);
        }
    }
    i2c_board_unlock();
    return err;
}

static bool i2c_get_active_slave(i2c_t *i2c, uint32_t *slave)
{
    if (i2c->instance->p_api == &g_i2c_master_on_iic) {
        iic_master_instance_ctrl_t *ctrl = (iic_master_instance_ctrl_t *)i2c->instance->p_ctrl;
        if (!ctrl->restarted) {
            return false;
        }

        *slave = ctrl->slave;
        return true;
    }

    if (i2c->instance->p_api == &g_i2c_master_on_sci_b) {
        sci_b_i2c_instance_ctrl_t *ctrl = (sci_b_i2c_instance_ctrl_t *)i2c->instance->p_ctrl;
        if (!ctrl->restarted) {
            return false;
        }

        *slave = ctrl->slave;
        return true;
    }

    return false;
}

static fsp_err_t i2c_encode_address(uint16_t address, uint8_t width, uint8_t *buffer)
{
    if (buffer == NULL) {
        return FSP_ERR_ASSERTION;
    }

    if (width == 1U) {
        if (address > 0xFFU) {
            return FSP_ERR_INVALID_ARGUMENT;
        }
        buffer[0] = (uint8_t)address;
        return FSP_SUCCESS;
    }

    if (width == 2U) {
        buffer[0] = (uint8_t)(address >> 8);
        buffer[1] = (uint8_t)address;
        return FSP_SUCCESS;
    }

    return FSP_ERR_INVALID_ARGUMENT;
}

static fsp_err_t i2c_transfer_segment(i2c_t *i2c, uint8_t *data, uint32_t length, bool read, bool restart, bool *started)
{
    if (started != NULL) {
        *started = false;
    }

#if BSP_CFG_RTOS == 2
    (void)xSemaphoreTake(i2c->completion, 0);
#endif

    i2c->event = (i2c_master_event_t)0;

    fsp_err_t err;
    if (read) {
        err = i2c->instance->p_api->read(i2c->instance->p_ctrl, data, length, restart);
    } else {
        err = i2c->instance->p_api->write(i2c->instance->p_ctrl, data, length, restart);
    }

    if (err != FSP_SUCCESS) {
        if (length != 0U) {
            printf("I2C: %s start failed, err=%lu\r\n",
                   read ? "read" : "write", (unsigned long)err);
        }
        return err;
    }

    if (started != NULL) {
        *started = true;
    }

#if BSP_CFG_RTOS == 2
    TickType_t timeout_ticks = (TickType_t)(((uint64_t)i2c->timeout_us * configTICK_RATE_HZ + 999999ULL) / 1000000ULL);
    if (timeout_ticks == 0U) {
        timeout_ticks = 1U;
    }
    bool timed_out = xSemaphoreTake(i2c->completion, timeout_ticks) != pdTRUE;
#else
    uint32_t waited_us = 0U;
    while (i2c->event == (i2c_master_event_t)0 && waited_us < i2c->timeout_us) {
        R_BSP_SoftwareDelay(1U, BSP_DELAY_UNITS_MICROSECONDS);
        ++waited_us;
    }
    bool timed_out = i2c->event == (i2c_master_event_t)0;
#endif

    if (timed_out) {
        if (length != 0U) {
            printf("I2C: %s completion timeout (%lu us)\r\n",
                   read ? "read" : "write", (unsigned long)i2c->timeout_us);
        }
        err = i2c->instance->p_api->abort(i2c->instance->p_ctrl);
        if (err != FSP_SUCCESS) {
            return err;
        }
        return FSP_ERR_TIMEOUT;
    }

    i2c_master_event_t expected_event = read ? I2C_MASTER_EVENT_RX_COMPLETE : I2C_MASTER_EVENT_TX_COMPLETE;
    if (i2c->event != expected_event) {
        if (length != 0U) {
            printf("I2C: %s aborted, event=%lu expected=%lu\r\n",
                   read ? "read" : "write", (unsigned long)i2c->event,
                   (unsigned long)expected_event);
        }
        return FSP_ERR_ABORTED;
    }

    return FSP_SUCCESS;
}

void i2c_callback(i2c_master_callback_args_t *p_args)
{
    if (p_args == NULL || p_args->p_context == NULL) {
        return;
    }

    i2c_t *i2c = (i2c_t *)p_args->p_context;
    i2c->event = p_args->event;

    if (p_args->event == I2C_MASTER_EVENT_TX_COMPLETE || p_args->event == I2C_MASTER_EVENT_RX_COMPLETE || p_args->event == I2C_MASTER_EVENT_ABORTED) {
#if BSP_CFG_RTOS == 2
        if (i2c->completion != NULL) {
            BaseType_t higher_priority_task_woken = pdFALSE;
            xSemaphoreGiveFromISR(i2c->completion, &higher_priority_task_woken);
            portYIELD_FROM_ISR(higher_priority_task_woken);
        }
#endif
    }
}

uint32_t IIC_Init(i2c_t *i2c)
{
    if (i2c == NULL || i2c->instance == NULL || i2c->instance->p_api == NULL || i2c->instance->p_ctrl == NULL || i2c->instance->p_cfg == NULL) {
        return FSP_ERR_ASSERTION;
    }

    if (i2c->opened) {
        return FSP_ERR_ALREADY_OPEN;
    }
    uint32_t claim_err = i2c_claim(i2c, false);
    if (claim_err != FSP_SUCCESS) {
        return claim_err;
    }

#if BSP_CFG_RTOS == 2
    if (i2c->completion == NULL) {
        i2c->completion = xSemaphoreCreateBinaryStatic(&i2c->completion_storage);
        if (i2c->completion == NULL) {
            i2c_unclaim_implicit(i2c);
            return FSP_ERR_OUT_OF_MEMORY;
        }
    }
    if (i2c != &s_board_i2c && i2c->transfer_mutex == NULL) {
        i2c->transfer_mutex = xSemaphoreCreateMutexStatic(&i2c->transfer_mutex_storage);
        if (i2c->transfer_mutex == NULL) {
            i2c_unclaim_implicit(i2c);
            return FSP_ERR_OUT_OF_MEMORY;
        }
    }
#endif

    i2c->cfg = *i2c->instance->p_cfg;
    if (i2c == &s_board_i2c) {
        s_board_iic_extend = *(const iic_master_extended_cfg_t *)i2c->cfg.p_extend;
        /* Original BRL/BRH=15, CKS=2 (~393 kHz). Divide clock by four. */
        s_board_iic_extend.clock_settings.cks_value = 4;
        i2c->cfg.rate = I2C_MASTER_RATE_STANDARD;
        i2c->cfg.p_extend = &s_board_iic_extend;
    }
    i2c->cfg.p_callback = i2c_callback;
    i2c->cfg.p_context = i2c;
    i2c->event = (i2c_master_event_t)0;
    if (i2c->timeout_us == 0U) {
        i2c->timeout_us = I2C_DEFAULT_TIMEOUT_US;
    }

    fsp_err_t err = i2c->instance->p_api->open(i2c->instance->p_ctrl, &i2c->cfg);
    if (err != FSP_SUCCESS) {
        i2c_unclaim_implicit(i2c);
        return err;
    }

    i2c->opened = true;
    return FSP_SUCCESS;
}

uint32_t IIC_DeInit(i2c_t *i2c)
{
    if (i2c == NULL || i2c->instance == NULL || i2c->instance->p_api == NULL || i2c->instance->p_ctrl == NULL) {
        return FSP_ERR_ASSERTION;
    }

    if (i2c == &s_board_i2c) {
        return FSP_ERR_IN_USE; /* Board clients must release their reference. */
    }

    if (!i2c->opened) {
        return FSP_ERR_NOT_OPEN;
    }

    uint32_t lock_err = i2c_transfer_lock(i2c);
    if (lock_err != FSP_SUCCESS) {
        return lock_err;
    }
    if (!i2c->opened) {
        i2c_transfer_unlock(i2c);
        return FSP_ERR_NOT_OPEN;
    }
    /* Close must also handle an unfinished stop=False transaction. */
    uint32_t active_slave = 0U;
    if (i2c_get_active_slave(i2c, &active_slave)) {
        fsp_err_t abort_err = i2c->instance->p_api->abort(i2c->instance->p_ctrl);
        if (abort_err != FSP_SUCCESS) {
            i2c_transfer_unlock(i2c);
            return abort_err;
        }
    }
    fsp_err_t err = i2c->instance->p_api->close(i2c->instance->p_ctrl);
    if (err != FSP_SUCCESS) {
        i2c_transfer_unlock(i2c);
        return err;
    }

    i2c->event = (i2c_master_event_t)0;
    i2c->opened = false;
    i2c_unclaim_implicit(i2c);
    i2c_transfer_unlock(i2c);
    return FSP_SUCCESS;
}

static uint32_t i2c_transfer_unlocked(i2c_t *i2c, uint32_t slave, i2c_segment_t *segments, uint32_t count, bool stop)
{
    if (i2c == NULL || i2c->instance == NULL || i2c->instance->p_api == NULL || i2c->instance->p_ctrl == NULL) {
        return FSP_ERR_ASSERTION;
    }

    if (slave > 0x7FU || segments == NULL || count == 0U) {
        return FSP_ERR_INVALID_ARGUMENT;
    }

    for (uint32_t i = 0U; i < count; ++i) {
        if (segments[i].read && (segments[i].data == NULL || segments[i].length == 0U)) {
            return FSP_ERR_INVALID_ARGUMENT;
        }
        if (!segments[i].read && segments[i].length > 0U && segments[i].data == NULL) {
            return FSP_ERR_INVALID_ARGUMENT;
        }
    }

    if (!i2c->opened) {
        return FSP_ERR_NOT_OPEN;
    }

    uint32_t active_slave = 0U;
    bool continuing = i2c_get_active_slave(i2c, &active_slave);
    if (continuing) {
        if (slave != active_slave) {
            fsp_err_t abort_err = i2c->instance->p_api->abort(i2c->instance->p_ctrl);
            return (abort_err == FSP_SUCCESS ? FSP_ERR_IN_USE : abort_err);
        }
    } else {
        fsp_err_t err = i2c->instance->p_api->slaveAddressSet(i2c->instance->p_ctrl, slave, I2C_MASTER_ADDR_MODE_7BIT);
        if (err != FSP_SUCCESS) {
            return err;
        }
    }

    uint8_t dummy = 0U;
    for (uint32_t i = 0U; i < count; ++i) {
        bool restart = i + 1U < count || !stop;
        uint8_t *data = segments[i].data;
        if (!segments[i].read && segments[i].length == 0U) {
            data = &dummy;
        }

        bool started = false;
        fsp_err_t err = i2c_transfer_segment(i2c, data, segments[i].length, segments[i].read, restart, &started);
        if (err != FSP_SUCCESS) {
            if (segments[i].length != 0U) {
                printf("I2C: slave=0x%02lX segment=%lu/%lu %s len=%lu err=%lu\r\n",
                       (unsigned long)slave, (unsigned long)(i + 1U),
                       (unsigned long)count, segments[i].read ? "read" : "write",
                       (unsigned long)segments[i].length, (unsigned long)err);
            }
            if (continuing && !started && err != FSP_ERR_TIMEOUT) {
                fsp_err_t abort_err = i2c->instance->p_api->abort(i2c->instance->p_ctrl);
                if (abort_err != FSP_SUCCESS) {
                    return abort_err;
                }
            }
            return err;
        }

        continuing = restart;
    }

    return FSP_SUCCESS;
}


uint32_t IIC_Transfer(i2c_t *i2c, uint32_t slave, i2c_segment_t *segments, uint32_t count, bool stop)
{
    if (i2c != &s_board_i2c) {
        uint32_t err = i2c_transfer_lock(i2c);
        if (err != FSP_SUCCESS) {
            return err;
        }
        err = i2c_transfer_unlocked(i2c, slave, segments, count, stop);
        if (err != FSP_SUCCESS) {
            /* An error must not strand the bus in a repeated-START state. */
            uint32_t active_slave = 0U;
            if (i2c != NULL && i2c->opened && i2c_get_active_slave(i2c, &active_slave)) {
                fsp_err_t abort_err = i2c->instance->p_api->abort(i2c->instance->p_ctrl);
                if (abort_err != FSP_SUCCESS) {
                    err = abort_err;
                }
            }
        }
        if (stop || err != FSP_SUCCESS) {
            i2c_transfer_unlock(i2c);
        }
        return err;
    }
    /* Do not leave the shared wire in a transaction between API calls. */
    if (!stop) {
        return FSP_ERR_UNSUPPORTED;
    }
    uint32_t err = i2c_board_lock();
    if (err != FSP_SUCCESS) {
        return err;
    }
    err = i2c_transfer_unlocked(i2c, slave, segments, count, true);
    i2c_board_unlock();
    return err;
}

uint32_t IIC_ReadRegSCCB(i2c_t *i2c, uint32_t slave, uint16_t reg,
    uint8_t address_bytes, uint8_t *value)
{
    if (value == NULL) {
        return FSP_ERR_INVALID_ARGUMENT;
    }
    uint8_t address[2];
    uint32_t err = i2c_encode_address(reg, address_bytes, address);
    if (err != FSP_SUCCESS) {
        return err;
    }
    bool shared = i2c == &s_board_i2c;
    err = shared ? i2c_board_lock() : i2c_transfer_lock(i2c);
    if (err != FSP_SUCCESS) {
        return err;
    }
    /* SCCB needs STOP between phases, but the shared bus stays locked. */
    i2c_segment_t segment = {.data = address, .length = address_bytes, .read = false};
    err = i2c_transfer_unlocked(i2c, slave, &segment, 1U, true);
    if (err != FSP_SUCCESS) {
        printf("SCCB: slave=0x%02lX reg=0x%04X address phase err=%lu\r\n",
               (unsigned long)slave, (unsigned int)reg, (unsigned long)err);
    }
    if (err == FSP_SUCCESS) {
        segment.data = value;
        segment.length = 1U;
        segment.read = true;
        err = i2c_transfer_unlocked(i2c, slave, &segment, 1U, true);
        if (err != FSP_SUCCESS) {
            printf("SCCB: slave=0x%02lX reg=0x%04X data phase err=%lu\r\n",
                   (unsigned long)slave, (unsigned int)reg, (unsigned long)err);
        }
    }
    if (err != FSP_SUCCESS && !shared && i2c != NULL && i2c->opened) {
        uint32_t active_slave = 0U;
        if (i2c_get_active_slave(i2c, &active_slave)) {
            (void)i2c->instance->p_api->abort(i2c->instance->p_ctrl);
        }
    }
    if (shared) {
        i2c_board_unlock();
    } else {
        i2c_transfer_unlock(i2c);
    }
    return err;
}

uint32_t IIC_ReadMemory(i2c_t *i2c, uint32_t slave, uint16_t mem_addr, uint8_t addr_width, uint8_t *rdata, uint16_t rlen)
{
    uint8_t address_data[2];
    fsp_err_t err = i2c_encode_address(mem_addr, addr_width, address_data);
    if (err != FSP_SUCCESS) {
        return err;
    }

    i2c_segment_t segments[2] = {
        {.data = address_data, .length = addr_width, .read = false},
        {.data = rdata, .length = rlen, .read = true},
    };
    return IIC_Transfer(i2c, slave, segments, 2U, true);
}

uint32_t IIC_ReadReg(i2c_t *i2c, uint32_t slave, uint16_t reg_addr, uint8_t addr_width, uint8_t *val, uint8_t val_width)
{
    if (val == NULL || (val_width != 1U && val_width != 2U)) {
        return FSP_ERR_INVALID_ARGUMENT;
    }

    return IIC_ReadMemory(i2c, slave, reg_addr, addr_width, val, val_width);
}

uint32_t IIC_Write(i2c_t *i2c, uint32_t slave, uint8_t *data, uint8_t length)
{
    if (data == NULL || length == 0U) {
        return FSP_ERR_INVALID_ARGUMENT;
    }

    i2c_segment_t segment = {.data = data, .length = length, .read = false};
    return IIC_Transfer(i2c, slave, &segment, 1U, true);
}

uint32_t IIC_WriteReg(i2c_t *i2c, uint32_t slave, uint16_t reg_addr, uint8_t addr_width, uint16_t val, uint8_t val_width)
{
    if (slave > 0x7FU || (val_width != 1U && val_width != 2U)) {
        return FSP_ERR_INVALID_ARGUMENT;
    }

    if (val_width == 1U && val > 0xFFU) {
        return FSP_ERR_INVALID_ARGUMENT;
    }

    uint8_t tx_data[4];
    fsp_err_t err = i2c_encode_address(reg_addr, addr_width, tx_data);
    if (err != FSP_SUCCESS) {
        return err;
    }

    if (val_width == 1U) {
        tx_data[addr_width] = (uint8_t)val;
    } else {
        tx_data[addr_width] = (uint8_t)(val >> 8);
        tx_data[addr_width + 1U] = (uint8_t)val;
    }

    err = IIC_Write(i2c, slave, tx_data, (uint8_t)(addr_width + val_width));
    if (err != FSP_SUCCESS) {
        printf("I2C: slave=0x%02lX reg=0x%04X write failed err=%lu\r\n",
               (unsigned long)slave, (unsigned int)reg_addr, (unsigned long)err);
    }
    return err;
}
