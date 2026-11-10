/* The native audio renderer (D-047): the console's audio server and DSP replaced by host code.
 * services_audio.c answers the IPC; this file's mixer runs on its own host thread at 48 kHz. */
#ifndef MKW_AUDIO_H
#define MKW_AUDIO_H

#include <stdint.h>

#include "rt.h"

typedef struct AudioRenderer AudioRenderer;

/* params: the AudioRendererParameter words as sent with OpenAudioRenderer (sample rate, sample
 * count, mix buffers, submixes, voices, sinks, effects, performance frames, flags, splitters,
 * splitter destinations, ...). frame is signalled after every rendered audio frame. */
AudioRenderer *audren_open(const uint32_t *params, int nparams, KEvent *frame);
/* RequestUpdate: input parameter blob -> output status blob. Returns a result code (0 = success). */
uint32_t audren_update(AudioRenderer *r, const uint8_t *in, uint64_t in_size, uint8_t *out, uint64_t out_size);
void audren_set_started(AudioRenderer *r, int started);
int audren_started(AudioRenderer *r);

#endif
