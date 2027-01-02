#pragma once
typedef struct SDL_mutex SDL_mutex;
SDL_mutex *SDL_CreateMutex(void);
void SDL_DestroyMutex(SDL_mutex *m);
void SDL_LockMutex(SDL_mutex *m);
void SDL_UnlockMutex(SDL_mutex *m);
