#pragma once
typedef struct { int value; } SDL_atomic_t;
static inline int SDL_AtomicGet(SDL_atomic_t *a) { return a->value; }
static inline void SDL_AtomicSet(SDL_atomic_t *a, int v) { a->value = v; }
