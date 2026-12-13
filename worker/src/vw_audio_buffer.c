#include "vw_audio_buffer.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "vw_log.h"

vw_audio_buffer_t* vw_audio_buffer_create(size_t max_samples) {
  if (max_samples == 0) return NULL;
  vw_audio_buffer_t* buf = (vw_audio_buffer_t*)calloc(1, sizeof(vw_audio_buffer_t));
  if (!buf) return NULL;
  buf->samples = (float*)calloc(max_samples, sizeof(float));
  if (!buf->samples) {
    free(buf);
    return NULL;
  }
  buf->max_samples = max_samples;
  buf->start_pts_us = -1;
  return buf;
}

void vw_audio_buffer_free(vw_audio_buffer_t* buf) {
  if (buf) {
    if (buf->samples) free(buf->samples);
    free(buf);
  }
}

// Advances start_pts_us by `samples` samples at 16 kHz (62.5 µs/sample) exactly, carrying the 0.5 µs remainder in
// start_pts_frac_us so repeated advancement never drifts (e.g. a 32,000-sample hop advances exactly 2,000,000 µs).
static void vw_audio_buffer_advance_pts(vw_audio_buffer_t* buf, int64_t samples) {
  buf->start_pts_us += samples * 62;
  buf->start_pts_frac_us += samples;  // each sample contributes 0.5 µs
  buf->start_pts_us += buf->start_pts_frac_us / 2;
  buf->start_pts_frac_us %= 2;
}

static bool vw_audio_buffer_append(vw_audio_buffer_t* buf, const int16_t* pcm16, size_t sample_count, int64_t pts_us,
                                   const char* mode) {
  if (!buf || !buf->samples || !pcm16 || sample_count == 0) return false;

  if (buf->count > 0) {
    int64_t expected_pts_us = buf->start_pts_us + (int64_t)((buf->count * 125U + (size_t)buf->start_pts_frac_us) / 2U);
    // A 16 kHz output sample spans 62.5 µs. Rational resampling can round adjacent VLC blocks to opposite sides of
    // that phase boundary, so tolerate one output sample before treating the new PTS as a real discontinuity.
    bool early = pts_us < expected_pts_us;
    uint64_t delta_us =
        early ? (uint64_t)expected_pts_us - (uint64_t)pts_us : (uint64_t)pts_us - (uint64_t)expected_pts_us;
    if (delta_us > 63) {
      vw_log_event(VW_LOG_LEVEL_DEBUG, "WORKER_AUDIO_DISCONTINUITY",
                   "mode=%s expected_pts_us=%" PRId64 " incoming_pts_us=%" PRId64 " delta_us=%s%" PRIu64
                   " discarded_samples=%zu",
                   mode, expected_pts_us, pts_us, early ? "-" : "", delta_us, buf->count);
      vw_audio_buffer_clear(buf);
    }
  }

  // Set initial start PTS if buffer is currently empty
  if (buf->count == 0) {
    buf->start_pts_us = pts_us;
    buf->start_pts_frac_us = 0;
  }

  for (size_t i = 0; i < sample_count; i++) {
    float norm = pcm16[i] / 32768.0f;
    buf->samples[buf->head] = norm;
    buf->head = (buf->head + 1) % buf->max_samples;
    if (buf->count < buf->max_samples) {
      buf->count++;
    } else {
      // Ring buffer overflow: drop oldest sample and advance start_pts_us by 1 sample (62.5 µs at 16 kHz)
      buf->dropped_samples++;
      vw_audio_buffer_advance_pts(buf, 1);
    }
  }
  return true;
}

bool vw_audio_buffer_append_s16le(vw_audio_buffer_t* buf, const int16_t* pcm16, size_t sample_count, int64_t pts_us) {
  return vw_audio_buffer_append(buf, pcm16, sample_count, pts_us, "ipc");
}

bool vw_audio_buffer_append_source_s16le(vw_audio_buffer_t* buf, const int16_t* pcm16, size_t sample_count,
                                         int64_t pts_us) {
  return vw_audio_buffer_append(buf, pcm16, sample_count, pts_us, "source");
}

size_t vw_audio_buffer_get_count(const vw_audio_buffer_t* buf) { return buf ? buf->count : 0; }

size_t vw_audio_buffer_get_available(const vw_audio_buffer_t* buf) { return vw_audio_buffer_get_count(buf); }

size_t vw_audio_buffer_get_samples(const vw_audio_buffer_t* buf, float* out_samples, size_t max_out,
                                   int64_t* out_pts_us) {
  if (!buf || !buf->samples || !out_samples || max_out == 0 || buf->count == 0) return 0;

  size_t to_copy = (buf->count < max_out) ? buf->count : max_out;
  size_t tail = (buf->head + buf->max_samples - buf->count) % buf->max_samples;

  for (size_t i = 0; i < to_copy; i++) {
    out_samples[i] = buf->samples[(tail + i) % buf->max_samples];
  }

  if (out_pts_us) {
    *out_pts_us = buf->start_pts_us;
  }
  return to_copy;
}

void vw_audio_buffer_drain(vw_audio_buffer_t* buf, size_t sample_count) {
  if (!buf || sample_count == 0 || buf->count == 0) return;

  size_t drained = (sample_count < buf->count) ? sample_count : buf->count;
  buf->count -= drained;
  vw_audio_buffer_advance_pts(buf, (int64_t)drained);

  if (buf->count == 0) {
    buf->head = 0;
    buf->start_pts_us = -1;
    buf->start_pts_frac_us = 0;
  }
}

void vw_audio_buffer_clear(vw_audio_buffer_t* buf) {
  if (!buf) return;
  buf->head = 0;
  buf->count = 0;
  buf->start_pts_us = -1;
  buf->start_pts_frac_us = 0;
}
