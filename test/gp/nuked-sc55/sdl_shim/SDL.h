/* Minimal SDL2 shim for building Nuked-SC55 headless (test/gp/sc55mon).
 * Implements just the surface mcu.cpp touches: atomics, mutexes, threads,
 * delay and the audio-device calls. The audio "device" captures the render
 * callback so sc55mon can pump it to keep the ring buffer moving. */
#pragma once
#include <stdint.h>
#include <stddef.h>

#define SDL_MAIN_HANDLED
#define SDLCALL

typedef uint8_t Uint8;
typedef uint16_t Uint16;
typedef uint32_t Uint32;
typedef int16_t Sint16;
typedef int32_t Sint32;

#include "SDL_atomic.h"
#include "SDL_mutex.h"
#include "SDL_audio.h"

/* threads */
typedef struct SDL_Thread SDL_Thread;
typedef int (*SDL_ThreadFunction)(void *);
SDL_Thread *SDL_CreateThread(SDL_ThreadFunction fn, const char *name, void *data);
void SDL_WaitThread(SDL_Thread *thread, int *status);

/* time */
void SDL_Delay(uint32_t ms);

/* init */
#define SDL_INIT_AUDIO 0x10
#define SDL_INIT_VIDEO 0x20
#define SDL_INIT_TIMER 0x1
int SDL_Init(uint32_t flags);
void SDL_Quit(void);
const char *SDL_GetError(void);
