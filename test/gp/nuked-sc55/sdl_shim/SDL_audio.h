#pragma once
#include <stdint.h>

enum {
  AUDIO_S8 = 0x8008, AUDIO_U8 = 0x0008,
  AUDIO_S16LSB = 0x8010, AUDIO_S16MSB = 0x9010,
  AUDIO_U16LSB = 0x0010, AUDIO_U16MSB = 0x1010,
  AUDIO_S32LSB = 0x8020, AUDIO_S32MSB = 0x9020,
  AUDIO_F32LSB = 0x8120, AUDIO_F32MSB = 0x9120,
};
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define AUDIO_S16SYS AUDIO_S16LSB
#else
#define AUDIO_S16SYS AUDIO_S16MSB
#endif

typedef uint32_t SDL_AudioDeviceID;
typedef void (*SDL_AudioCallback)(void *userdata, uint8_t *stream, int len);

typedef struct SDL_AudioSpec {
  int freq;
  uint16_t format;
  uint8_t channels;
  uint8_t silence;
  uint16_t samples;
  uint16_t padding;
  uint32_t size;
  SDL_AudioCallback callback;
  void *userdata;
} SDL_AudioSpec;

int SDL_GetNumAudioDevices(int iscapture);
const char *SDL_GetAudioDeviceName(int index, int iscapture);
SDL_AudioDeviceID SDL_OpenAudioDevice(const char *device, int iscapture,
                                      const SDL_AudioSpec *desired,
                                      SDL_AudioSpec *obtained, int allowed_changes);
void SDL_PauseAudioDevice(SDL_AudioDeviceID dev, int pause_on);
void SDL_CloseAudioDevice(SDL_AudioDeviceID dev);
void SDL_CloseAudio(void);

/* harness hook: saved callback from SDL_OpenAudioDevice */
extern SDL_AudioCallback shim_audio_callback;
extern void *shim_audio_userdata;
extern int shim_audio_channels;
void Shim_PumpAudio(int frames); /* consume `frames` stereo frames */
