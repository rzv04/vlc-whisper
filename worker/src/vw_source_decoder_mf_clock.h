#ifndef VW_SOURCE_DECODER_MF_CLOCK_H_
#define VW_SOURCE_DECODER_MF_CLOCK_H_

#include <stddef.h>
#include <stdint.h>

// A decoded 16 kHz sample spans exactly 625 Media Foundation ticks of 100 ns.
#define VW_MF_TICKS_PER_PCM_SAMPLE 625

// Advances the decoder clock without rounding each block to microseconds.
static inline int64_t vw_mf_clock_advance(int64_t pts_100ns, size_t samples) {
  return pts_100ns + (int64_t)samples * VW_MF_TICKS_PER_PCM_SAMPLE;
}

#endif  // VW_SOURCE_DECODER_MF_CLOCK_H_
