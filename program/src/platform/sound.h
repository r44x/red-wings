/* Sound output (SDL3): the default playback device, fed with the audio renderer's frames. */
#ifndef RW_PLATFORM_SOUND_H
#define RW_PLATFORM_SOUND_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

bool sound_open(char *msg, size_t cap);
void sound_close(void);
/* 0..1; and paused: frames are dropped and what was queued is cleared. */
void sound_set_volume(float v);
void sound_set_paused(bool paused);
/* An audio_output_fn: queues one frame of 16-bit stereo. Safe from any thread. */
void sound_push(const int16_t *stereo, uint32_t frames, uint32_t rate, void *user);
/* How much sound is queued for the device, in milliseconds (0 before the first frame): a game paced
   by its own clock keeps this steady to stay in step with the sound card's. */
double sound_queued_ms(void);

#endif
