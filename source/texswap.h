#pragma once
/* texswap.c: textures nothing in a very large scene uses keep only their small levels there */
#include <stdint.h>
void texswap_source(int fd, uint32_t pack_off, uint32_t stored_len, uint32_t tail_off); /* the file being loaded; fd < 0: none */
void texswap_upload(unsigned id, int level, unsigned fmt, int w, int h); /* before an upload that reaches vitaGL; fmt 0: not to be taken away */
void texswap_forget(unsigned id);         /* before the texture is deleted or made again (drawing thread) */
void texswap_scene(const uint8_t *scene); /* game thread, setup of a streamed scene done */
void texswap_left(void);                  /* game thread, the mission is over */
void texswap_frame(void);                 /* drawing thread, before a frame */
extern volatile int texswap_out;          /* textures that have only their small levels */
void texswap_now(unsigned id);            /* drawing thread: all of it, now (drawn into another texture) */
