#ifndef CAMERA_BOARD_H
#define CAMERA_BOARD_H

#include <stddef.h>
#include "camera/camera.h"

typedef struct {
    uint16_t width;
    uint16_t height;
    uint16_t fps; /* Zero keeps the sensor initialization default. */
    uint8_t mirror; /* 0: keep init default, 1: clear, 2: set horizontal mirror bits. */
} CameraBoardSettings;

uint32_t Camera_BoardConfigure(CameraInterfaceEnum interface, const CameraBoardSettings *settings);
uint32_t Camera_BoardGetSettings(CameraInterfaceEnum interface, CameraBoardSettings *settings);
uint32_t Camera_BoardGetConfiguredFPS(CameraInterfaceEnum interface, float *fps);
uint32_t Camera_BoardMeasureFPS(CameraInterfaceEnum interface, uint32_t interval_ms, float *fps);
/* Read or change only horizontal mirror bits of an active sensor.
 * Caller serializes session controls; no capture/display reconfiguration. */
uint32_t Camera_BoardMirror(CameraInterfaceEnum interface, bool set, bool enable, uint8_t *readback);

/* J300 DVP, RGB565 640x480. Call from a task after SDRAM and camera XCLK
 * are ready. Lifecycle calls must be serialized by the application.
 * The board owns the returned DVP object; release it with Deinitialize. */
uint32_t Camera_BoardInitialize(CameraModelEnum model, Camera **camera);
uint32_t Camera_BoardDeinitialize(void);

/* One independent object per interface. OV7725 is DVP-only.
 * Supply an initialized SCCB bus and the matching CEU/VIN instance.
 * The caller owns that bus and all capture buffers, and prepares power,
 * XCLK and SDRAM. This entry neither starts capture nor initializes HDMI.
 * Reinitializing an occupied interface returns FSP_ERR_IN_USE.
 * Stop all users before deinitializing that interface; release caller-owned
 * buffers/bus only after success. Serialize lifecycle and sensor control
 * calls across both interfaces; DMA capture can run on both simultaneously. */
uint32_t Camera_BoardInitializeWithConfig(const CameraConfig *config, Camera **camera);
uint32_t Camera_BoardDeinitializeInterface(CameraInterfaceEnum interface);

/* OV5640 MIPI, 1024x600, VIN RGB565 output, three dynamic SDRAM frames.
 * Uses board IIC0, module 24 MHz oscillator and existing VIN/CSI configuration.
 * Call CameraStartCapture(camera, NULL), then CameraIsCaptureDone(camera).
 * Frames rotate continuously; copy promptly, or stop capture before reading
 * a stable frame (poll CameraIsCaptureDone again after stopping).
 * Stop all readers before DeinitializeInterface(MIPI_CSI),
 * which releases the board-owned buffers and IIC0 reference.
 * Do not change resolution/format on this fixed-size board configuration.
 * MIPI CSI and the MIPI display share PHY hardware and cannot run together. */
uint32_t Camera_BoardInitializeMIPI(Camera **camera);

/* Two OV5640 modules on board IIC0. Both must initially be idle.
 * Owns DVP XCLK and three dynamic frames per path; returns running objects.
 * DVP: 640x480 RGB565 at SCCB 0x3D. MIPI: 1024x600 RGB565 at 0x3C.
 * Poll each object with CameraIsCaptureDone; frames rotate and are borrowed.
 * CameraStopCapture stops either path independently without freeing its frames;
 * CameraStartCapture(camera, NULL) restarts that path. Serialize all controls.
 * CameraDual_Stop closes both and frees resources; retry it after cleanup errors.
 * Do not reset sensors or change format/resolution during a dual session.
 * Stop all image readers before releasing buffers. This is not frame sync. */
uint32_t CameraDual_Start(Camera **dvp, Camera **mipi);
uint32_t CameraDual_StartModel(CameraModelEnum dvp_model, Camera **dvp, Camera **mipi);
uint32_t CameraDual_Stop(void);
/* Active includes resources retained after failed cleanup; retry Stop.
 * Running describes a successfully started dual session until Stop is called. */
bool CameraDual_IsActive(void);
bool CameraDual_IsRunning(void);
/* Copy one RGB565 frame into caller-owned memory. Pauses only the selected
 * path and restarts it before returning. Serialize with all camera controls.
 * timeout_ms bounds waiting for a completed frame, not stop/restart time.
 * On stop/restart failure, call CameraDual_Stop to clean up the session. */
uint32_t CameraDual_CopyFrame(CameraInterfaceEnum interface, uint8_t *buffer,
    size_t size, uint32_t timeout_ms);

/* Dual HDMI preview uses independent copies. Single MIPI ShowFrame enables
 * automatic VIN-completion-driven GLCDC buffer switching until MIPI_Stop;
 * each call waits for a new submission. Do not access the LCD independently
 * during that session. ShowBoth samples MIPI directly into the right panel
 * at half or quarter resolution for bandwidth-limited bring-up. */
uint32_t CameraDual_ShowFrame(CameraInterfaceEnum interface);
uint32_t CameraDual_ShowBoth(void);

/* MIPI OV5640 only: hold the unused DVP sensor in reset so the two
 * OV5640 modules cannot collide at SCCB address 0x3C. Reuse the existing
 * VIN three-frame SDRAM allocation, PHY/CSI and sensor configuration.
 * No CEU, GPT10 XCLK or HDMI preview is started. Stop releases only the
 * MIPI session; after a cleanup failure, call Stop again to retry. */
uint32_t CameraMIPI_Start(Camera **mipi);
uint32_t CameraMIPI_Stop(void);
bool CameraMIPI_IsActive(void);
bool CameraMIPI_IsRunning(void);

/* OV5640 or OV7725 DVP -> CEU A/B -> HDMI preview, controlled by a task.
 * Start is non-blocking; Start() keeps OV5640 as the legacy default. */
bool CameraPreview_Start(void);
bool CameraPreview_StartModel(CameraModelEnum model);
/* Single-camera VGA RGB565 snapshot copied by the running preview task.
 * Returns only when its destination is no longer in use; no DMA ring exposed.
 * CameraPreview_CopyFrame cannot run concurrently with another snapshot. */
uint32_t CameraPreview_CopyFrame(uint8_t *buffer, size_t size, uint32_t timeout_ms);
/* Retry cleanup of resources retained after a failed preview task shutdown.
 * The caller must first wait for CameraPreview_IsRunning() to become false. */
uint32_t CameraPreview_Cleanup(void);
void CameraPreview_RequestStop(void);
bool CameraPreview_IsRunning(void);
CameraModelEnum CameraPreview_GetModel(void);
uint32_t CameraPreview_GetLastError(void);

#endif
