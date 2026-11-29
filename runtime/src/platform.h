/* Host platform services (SDL2). */
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct { uint32_t msg, wparam, lparam; } PlatMsg;

/* window message queue fed by SDL events */
bool plat_poll_msg(PlatMsg* m, bool remove);
void plat_post_msg(uint32_t msg, uint32_t wparam, uint32_t lparam);
int plat_msg_pending(void);
bool plat_wait_event(uint32_t ms);

/* guest's idea of the client area vs. the real drawable */
void plat_set_guest_size(int w, int h);
void plat_get_guest_size(int* w, int* h);
void plat_drawable_size(int* w, int* h);
void plat_screen_size(int* w, int* h);

/* GL */
bool plat_gl_create(void);
void plat_gl_swap(void);
void* plat_gl_getproc(const char* name);
void plat_gl_swap_interval(int n);

/* input state for DirectInput */
typedef struct { uint32_t ofs, data, time, seq; } DiEvent;
extern volatile uint8_t g_dikeys[256];     /* DIK scan codes, 0x80 = down */
void plat_mouse_take_delta(int* dx, int* dy, int* dz);
uint8_t plat_mouse_buttons(void);          /* bit0 left, bit1 right, bit2 middle */
void plat_mouse_pos(int* x, int* y);       /* guest client coordinates */
void plat_warp_mouse(int x, int y);
int plat_key_events(DiEvent* out, int max, bool remove);
int plat_mouse_events(DiEvent* out, int max, bool remove);
/* virtual steering wheel from touch / tilt: x in -1..1, throttle/brake 0..1 */
void plat_joystick(float* steer, float* accel, float* brake);

/* audio: callback mixes interleaved stereo s16 */
typedef void (*PlatAudioCb)(int16_t* out, int frames);
bool plat_audio_open(int rate, PlatAudioCb cb);
void plat_audio_lock(void);
void plat_audio_unlock(void);
int plat_audio_rate(void);

/* touch overlay drawn after each frame */
void touch_draw(int w, int h);
bool touch_event(int type, float x, float y, long finger);
void plat_type_text(const char* text);
