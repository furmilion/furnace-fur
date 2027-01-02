/* SDL2 shim implementation for headless Nuked-SC55 (see SDL.h). */
#include "SDL.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

struct SDL_mutex { int locked; };
struct SDL_Thread { SDL_ThreadFunction fn; void *data; };

SDL_AudioCallback shim_audio_callback = 0;
void *shim_audio_userdata = 0;
int shim_audio_channels = 2;

SDL_Thread *SDL_CreateThread(SDL_ThreadFunction fn, const char *name, void *data) {
  (void)name;
  SDL_Thread *t = (SDL_Thread *)calloc(1, sizeof(SDL_Thread));
  t->fn = fn;
  t->data = data;
  return t;
}
void SDL_WaitThread(SDL_Thread *thread, int *status) {
  if (status) *status = 0;
  free(thread);
}

void SDL_Delay(uint32_t ms) { (void)ms; }

SDL_mutex *SDL_CreateMutex(void) { return (SDL_mutex *)calloc(1, sizeof(SDL_mutex)); }
void SDL_DestroyMutex(SDL_mutex *m) { free(m); }
void SDL_LockMutex(SDL_mutex *m) { if (m) m->locked = 1; }
void SDL_UnlockMutex(SDL_mutex *m) { if (m) m->locked = 0; }

int SDL_Init(uint32_t flags) { (void)flags; return 0; }
void SDL_Quit(void) {}
const char *SDL_GetError(void) { return "shim"; }

int SDL_GetNumAudioDevices(int iscapture) { (void)iscapture; return 1; }
const char *SDL_GetAudioDeviceName(int index, int iscapture) {
  (void)index; (void)iscapture; return "shim";
}
SDL_AudioDeviceID SDL_OpenAudioDevice(const char *device, int iscapture,
                                      const SDL_AudioSpec *desired,
                                      SDL_AudioSpec *obtained, int allowed_changes) {
  (void)device; (void)iscapture; (void)allowed_changes;
  shim_audio_callback = desired->callback;
  shim_audio_userdata = desired->userdata;
  shim_audio_channels = desired->channels ? desired->channels : 2;
  if (obtained) *obtained = *desired;
  return 1;
}
void SDL_PauseAudioDevice(SDL_AudioDeviceID dev, int pause_on) { (void)dev; (void)pause_on; }
void SDL_CloseAudioDevice(SDL_AudioDeviceID dev) { (void)dev; }
void SDL_CloseAudio(void) {}

void Shim_PumpAudio(int frames) {
  if (!shim_audio_callback) return;
  static uint8_t buf[8192];
  int len = frames * shim_audio_channels * (int)sizeof(int16_t);
  while (len > 0) {
    int chunk = len > (int)sizeof(buf) ? (int)sizeof(buf) : len;
    memset(buf, 0, chunk);
    shim_audio_callback(shim_audio_userdata, buf, chunk);
    len -= chunk;
  }
}
