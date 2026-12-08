"""Compile real board configuration/FPS functions against deterministic host fakes."""
import os
from pathlib import Path
import re
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
src = (root / 'ports/renesas-ra8/peripheral/camera_board.c').read_text()
def function(name):
    match = re.search(r'^(?:static )?(?:uint32_t|bool|CameraBoardState \*)\s*' + name + r'\([^\n]*\)\n\{', src, re.M)
    assert match, name
    end = match.end()
    depth = 1
    while depth:
        depth += (src[end] == '{') - (src[end] == '}')
        end += 1
    return src[match.start():end]

prefix = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
typedef int CameraInterfaceEnum;
enum { CAMERA_INTERFACE_DVP, CAMERA_INTERFACE_MIPI_CSI };
enum { FSP_SUCCESS, FSP_ERR_INVALID_ARGUMENT, FSP_ERR_INVALID_SIZE, FSP_ERR_IN_USE, FSP_ERR_NOT_OPEN, FSP_ERR_UNSUPPORTED };
typedef struct { uint16_t width,height,fps; } CameraBoardSettings;
typedef struct { void *getCalFPS; } Camera;
typedef struct { Camera camera; void *owned_bus,*frame_allocation; bool initialized,capture_ready; float configured_fps; uint32_t generation; } CameraBoardState;
static CameraBoardState s_dvp_camera,s_mipi_camera;
static CameraBoardSettings s_dvp_settings={640,480,0},s_mipi_settings={1024,600,0};
static bool s_preview_active,s_dual_owned,s_dual_running,s_preview_stop_requested,s_preview_xclk_open;
static void *s_capture_allocation,*s_preview_lcd;
enum { CAMERA_SNAPSHOT_IDLE, CAMERA_SNAPSHOT_PENDING, CAMERA_SNAPSHOT_COPYING, CAMERA_SNAPSHOT_DONE };
static struct { int state; } s_preview_snapshot;
#define taskENTER_CRITICAL() ((void)0)
#define taskEXIT_CRITICAL() ((void)0)
#define pdMS_TO_TICKS(x) (x)
#define portTICK_PERIOD_MS 1
 typedef uint32_t TickType_t;
static uint32_t ticks,count,error,mode,set_calls,get_calls;
static uint32_t CameraSetFPS(Camera *c,uint16_t f,uint16_t *a,bool b) { (void)c;(void)b;set_calls++;*a=f-1;return error; }
static uint32_t CameraGetCalFPS(Camera *c,float *a) { (void)c;get_calls++;*a=29.5f;return error; }
static uint32_t CameraGetCaptureCnt(Camera *c,uint32_t *a) { (void)c;*a=count;return error; }
static TickType_t xTaskGetTickCount(void) { return ticks; }
static void vTaskDelay(uint32_t ms) { ticks+=ms;count+=30;if(mode==1)s_preview_stop_requested=true;if(mode==2)s_dvp_camera.generation++; }
'''
functions = ['cameraBoardState','cameraPreviewHasResources','Camera_BoardGetSettings','Camera_BoardConfigure','cameraApplyFPS','cameraSessionReady','Camera_BoardGetConfiguredFPS','Camera_BoardMeasureFPS']
macros = '\n'.join(re.findall(r'^#define CAMERA_(?:PREVIEW|DUAL_DVP)_FRAME_BYTES[^\n]*',src,re.M))
main = r'''
int main(void) {
 CameraBoardSettings q={320,240,15},v={640,480,0},m={1024,600,0},bad={321,240,15},out;
 assert(Camera_BoardConfigure(0,&q)==0);
 assert(CAMERA_PREVIEW_FRAME_BYTES==153600 && CAMERA_DUAL_DVP_FRAME_BYTES==153600);
 assert(Camera_BoardConfigure(0,&bad)==FSP_ERR_INVALID_SIZE);
 assert(Camera_BoardGetSettings(0,&out)==0 && out.width==320 && out.fps==15);
 assert(Camera_BoardConfigure(1,&q)==FSP_ERR_INVALID_SIZE);
 assert(Camera_BoardConfigure(1,&m)==0);
 assert(Camera_BoardConfigure(3,&q)==FSP_ERR_INVALID_ARGUMENT);
 assert(Camera_BoardConfigure(0,NULL)==FSP_ERR_INVALID_ARGUMENT);
 #define BUSY(field,value,zero) field=value; assert(Camera_BoardConfigure(0,&v)==FSP_ERR_IN_USE); assert(s_dvp_settings.width==320); field=zero
 BUSY(s_preview_active,true,false); BUSY(s_dual_owned,true,false);
 BUSY(s_capture_allocation,(void*)1,NULL); BUSY(s_preview_lcd,(void*)1,NULL);
 BUSY(s_preview_xclk_open,true,false); BUSY(s_dvp_camera.owned_bus,(void*)1,NULL);
 BUSY(s_mipi_camera.frame_allocation,(void*)1,NULL); BUSY(s_mipi_camera.initialized,true,false);
 for(int i=1;i<=3;i++){ s_preview_snapshot.state=i;assert(Camera_BoardConfigure(0,&v)==FSP_ERR_IN_USE); } s_preview_snapshot.state=0;
 assert(Camera_BoardConfigure(0,&v)==0 && CAMERA_PREVIEW_FRAME_BYTES==614400);
 assert(cameraApplyFPS(&s_dvp_camera,&v)==0 && s_dvp_camera.configured_fps==0);
 s_dvp_camera.camera.getCalFPS=(void*)1;
 assert(cameraApplyFPS(&s_dvp_camera,&v)==0 && s_dvp_camera.configured_fps==29.5f && get_calls==1);
 assert(cameraApplyFPS(&s_dvp_camera,&q)==0 && s_dvp_camera.configured_fps==14 && set_calls==1);
 error=99;assert(cameraApplyFPS(&s_dvp_camera,&q)==99 && s_dvp_camera.configured_fps==0);
 assert(cameraApplyFPS(&s_dvp_camera,&v)==99);error=0;
 s_dvp_camera.initialized=true;s_preview_active=true;
 float fps=-1;assert(Camera_BoardGetConfiguredFPS(0,&fps)==FSP_ERR_NOT_OPEN);
 s_dvp_camera.capture_ready=true;
 assert(Camera_BoardGetConfiguredFPS(0,&fps)==0);
 assert(Camera_BoardMeasureFPS(0,1000,&fps)==0 && fps==30);
 assert(Camera_BoardMeasureFPS(0,500,&fps)==0 && fps==60);
 assert(Camera_BoardMeasureFPS(0,99,&fps)==FSP_ERR_INVALID_ARGUMENT);
 assert(Camera_BoardMeasureFPS(0,10001,&fps)==FSP_ERR_INVALID_ARGUMENT);
 mode=1;assert(Camera_BoardMeasureFPS(0,1000,&fps)==FSP_ERR_NOT_OPEN);
 s_preview_stop_requested=false;mode=2;assert(Camera_BoardMeasureFPS(0,1000,&fps)==FSP_ERR_NOT_OPEN);
 puts("camera_config: all assertions passed");
}
'''
out = Path(os.environ.get('TEMP', tempfile.gettempdir())) / 'codex-artifacts' / 'camera_config'
out.mkdir(parents=True, exist_ok=True)
source = out / 'test.c'
source.write_text(prefix + macros + '\n' + '\n'.join(map(function,functions)) + main)
exe = out / 'test.exe'
subprocess.run(['gcc','-std=c11','-Wall','-Wextra','-Werror',str(source),'-o',str(exe)],check=True)
subprocess.run([str(exe)],check=True)
