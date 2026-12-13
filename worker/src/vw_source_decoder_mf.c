#ifdef _WIN32

#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <propvarutil.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#include "vw_source_decoder.h"
#include "vw_source_decoder_mf_clock.h"

struct vw_source_decoder {
  IMFSourceReader* p_reader;
  int64_t duration_us;
  int64_t current_pts_100ns;
  int64_t seek_target_100ns;
  bool eof_reached;
  int16_t* leftover_buffer;
  size_t leftover_capacity;
  size_t leftover_count;
  bool com_initialized;
};

// URL decode helper to convert file URI (e.g. file:///C:/video%20file.mp4) to native Windows path.
// Preserves UNC authority: file://server/share/video.mp4 -> \\server\share\video.mp4
static bool vw_source_decoder_normalize_win32_path(const char* url, char* out_path, size_t max_out) {
  if (!url || !out_path || max_out == 0) return false;
  const char* src = url;
  bool is_unc = false;

  // Strip file:/// (local) vs file:// (UNC authority). file:///C:/... is local,
  // file://server/share/... is UNC and must retain leading \\.
  if (strncmp(src, "file:///", 8) == 0) {
    src += 8;
  } else if (strncmp(src, "file://", 7) == 0) {
    src += 7;
    // Any file:// not followed by third slash carries an authority component.
    // Treat non-empty authority that is not "localhost" as UNC.
    if (src[0] != '\0' && src[0] != '/') {
      // file://localhost/C:/... should be treated as local
      if (strncmp(src, "localhost/", 10) == 0) {
        src += 10;
      } else {
        is_unc = true;
      }
    }
  }

  size_t dst_idx = 0;
  if (is_unc) {
    if (max_out < 3) {
      out_path[0] = '\0';
      return false;
    }
    out_path[0] = '\\';
    out_path[1] = '\\';
    dst_idx = 2;
  }
  while (*src && dst_idx + 1 < max_out) {
    if (*src == '%' && src[1] && src[2]) {
      char hex[3] = {src[1], src[2], '\0'};
      char* end = NULL;
      long val = strtol(hex, &end, 16);
      if (end == hex + 2) {
        if (val == 0) return false;
        out_path[dst_idx++] = (char)val;
        src += 3;
        continue;
      }
    }
    if (*src == '/') {
      out_path[dst_idx++] = '\\';
    } else {
      out_path[dst_idx++] = *src;
    }
    src++;
  }
  out_path[dst_idx] = '\0';
  return *src == '\0';
}

vw_source_decoder_t* vw_source_decoder_open(const char* url, vw_source_decoder_info_t* info) {
  if (!url || url[0] == '\0') return NULL;

  // Media Foundation requires COM to be initialized on the calling thread.
  // Use MULTITHREADED apartment suitable for worker threads; balance every
  // successful CoInitializeEx with CoUninitialize on the decoder's lifetime.
  // RPC_E_CHANGED_MODE means an incompatible apartment is already active — MF cannot be used safely, fail closed.
  HRESULT co_hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
  if (co_hr == RPC_E_CHANGED_MODE) {
    return NULL;
  }
  if (FAILED(co_hr)) {
    return NULL;
  }
  bool com_initialized = (co_hr == S_OK || co_hr == S_FALSE);
  bool need_com_uninit_on_fail = com_initialized;

  char clean_path[4096];
  if (!vw_source_decoder_normalize_win32_path(url, clean_path, sizeof(clean_path))) {
    if (need_com_uninit_on_fail) CoUninitialize();
    return NULL;
  }

  int wlen = MultiByteToWideChar(CP_UTF8, 0, clean_path, -1, NULL, 0);
  if (wlen <= 0) {
    if (need_com_uninit_on_fail) CoUninitialize();
    return NULL;
  }

  wchar_t* wpath = (wchar_t*)malloc((size_t)wlen * sizeof(wchar_t));
  if (!wpath) {
    if (need_com_uninit_on_fail) CoUninitialize();
    return NULL;
  }
  MultiByteToWideChar(CP_UTF8, 0, clean_path, -1, wpath, wlen);

  IMFSourceReader* pReader = NULL;
  HRESULT hr = MFCreateSourceReaderFromURL(wpath, NULL, &pReader);
  free(wpath);

  if (FAILED(hr) || !pReader) {
    if (need_com_uninit_on_fail) CoUninitialize();
    return NULL;
  }

  // Deselect all streams then select the first audio stream
  pReader->lpVtbl->SetStreamSelection(pReader, (DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
  hr = pReader->lpVtbl->SetStreamSelection(pReader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE);
  if (FAILED(hr)) {
    pReader->lpVtbl->Release(pReader);
    if (need_com_uninit_on_fail) CoUninitialize();
    return NULL;
  }

  // Configure target output media type to PCM 16kHz 16-bit Mono
  IMFMediaType* pPartialType = NULL;
  hr = MFCreateMediaType(&pPartialType);
  if (FAILED(hr) || !pPartialType) {
    pReader->lpVtbl->Release(pReader);
    if (need_com_uninit_on_fail) CoUninitialize();
    return NULL;
  }

  pPartialType->lpVtbl->SetGUID(pPartialType, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
  pPartialType->lpVtbl->SetGUID(pPartialType, &MF_MT_SUBTYPE, &MFAudioFormat_PCM);
  pPartialType->lpVtbl->SetUINT32(pPartialType, &MF_MT_AUDIO_NUM_CHANNELS, 1);
  pPartialType->lpVtbl->SetUINT32(pPartialType, &MF_MT_AUDIO_SAMPLES_PER_SECOND, 16000);
  pPartialType->lpVtbl->SetUINT32(pPartialType, &MF_MT_AUDIO_BITS_PER_SAMPLE, 16);

  hr = pReader->lpVtbl->SetCurrentMediaType(pReader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, NULL, pPartialType);
  pPartialType->lpVtbl->Release(pPartialType);

  if (FAILED(hr)) {
    pReader->lpVtbl->Release(pReader);
    if (need_com_uninit_on_fail) CoUninitialize();
    return NULL;
  }

  vw_source_decoder_t* decoder = (vw_source_decoder_t*)calloc(1, sizeof(vw_source_decoder_t));
  if (!decoder) {
    pReader->lpVtbl->Release(pReader);
    if (need_com_uninit_on_fail) CoUninitialize();
    return NULL;
  }

  decoder->p_reader = pReader;
  decoder->duration_us = -1;
  decoder->com_initialized = com_initialized;

  // Retrieve media duration if available
  PROPVARIANT var;
  PropVariantInit(&var);
  if (SUCCEEDED(pReader->lpVtbl->GetPresentationAttribute(pReader, (DWORD)MF_SOURCE_READER_MEDIASOURCE, &MF_PD_DURATION,
                                                          &var)) &&
      var.vt == VT_UI8) {
    decoder->duration_us = (int64_t)(var.uhVal.QuadPart / 10);  // 100ns to us
  }
  PropVariantClear(&var);

  if (info) {
    info->duration_us = decoder->duration_us;
    info->channels = 1;
    info->sample_rate = 16000;
    snprintf(info->container_format, sizeof(info->container_format), "MediaFoundation");
  }

  return decoder;
}

bool vw_source_decoder_seek(vw_source_decoder_t* decoder, int64_t target_pts_us) {
  if (!decoder || !decoder->p_reader || target_pts_us < INT64_MIN / 10 || target_pts_us > INT64_MAX / 10) return false;

  int64_t target_pts_100ns = target_pts_us * 10;
  PROPVARIANT var;
  PropVariantInit(&var);
  var.vt = VT_I8;
  var.hVal.QuadPart = target_pts_100ns;

  HRESULT hr = decoder->p_reader->lpVtbl->SetCurrentPosition(decoder->p_reader, &GUID_NULL, &var);
  PropVariantClear(&var);

  if (SUCCEEDED(hr)) {
    decoder->current_pts_100ns = target_pts_100ns;
    decoder->seek_target_100ns = target_pts_100ns;
    decoder->eof_reached = false;
    decoder->leftover_count = 0;
    return true;
  }
  return false;
}

vw_source_decoder_read_status_t vw_source_decoder_read_s16le(vw_source_decoder_t* decoder, int16_t* out_pcm,
                                                             size_t max_samples, size_t* out_sample_count,
                                                             int64_t* out_pts_us) {
  if (out_sample_count) *out_sample_count = 0;
  if (!decoder || !decoder->p_reader || !out_pcm || max_samples == 0 || !out_sample_count)
    return VW_SOURCE_DECODER_READ_ERROR;
  if (decoder->eof_reached) return VW_SOURCE_DECODER_READ_EOF;

  size_t total_samples = 0;

  // Drain any leftovers first
  if (decoder->leftover_count > 0) {
    size_t to_copy = decoder->leftover_count < max_samples ? decoder->leftover_count : max_samples;
    memcpy(out_pcm, decoder->leftover_buffer, to_copy * sizeof(int16_t));
    if (out_pts_us && total_samples == 0) {
      *out_pts_us = decoder->current_pts_100ns / 10;
    }
    total_samples += to_copy;
    decoder->current_pts_100ns = vw_mf_clock_advance(decoder->current_pts_100ns, to_copy);

    if (to_copy < decoder->leftover_count) {
      memmove(decoder->leftover_buffer, decoder->leftover_buffer + to_copy,
              (decoder->leftover_count - to_copy) * sizeof(int16_t));
      decoder->leftover_count -= to_copy;
      *out_sample_count = total_samples;
      return VW_SOURCE_DECODER_READ_OK;
    } else {
      decoder->leftover_count = 0;
    }
  }

  while (total_samples < max_samples && !decoder->eof_reached) {
    DWORD dwStreamIndex = 0;
    DWORD dwStreamFlags = 0;
    LONGLONG llTimestamp = 0;
    IMFSample* pSample = NULL;

    HRESULT hr = decoder->p_reader->lpVtbl->ReadSample(decoder->p_reader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0,
                                                       &dwStreamIndex, &dwStreamFlags, &llTimestamp, &pSample);

    if (FAILED(hr)) {
      if (pSample) pSample->lpVtbl->Release(pSample);
      return VW_SOURCE_DECODER_READ_ERROR;
    }

    if (dwStreamFlags & MF_SOURCE_READERF_ENDOFSTREAM) {
      decoder->eof_reached = true;
      if (pSample) pSample->lpVtbl->Release(pSample);
      break;
    }

    if (!pSample) {
      *out_sample_count = total_samples;
      return total_samples > 0 ? VW_SOURCE_DECODER_READ_OK : VW_SOURCE_DECODER_READ_AGAIN;
    }

    IMFMediaBuffer* pBuffer = NULL;
    hr = pSample->lpVtbl->ConvertToContiguousBuffer(pSample, &pBuffer);
    if (SUCCEEDED(hr) && pBuffer) {
      BYTE* pAudioData = NULL;
      DWORD cbCurrentLength = 0;
      hr = pBuffer->lpVtbl->Lock(pBuffer, &pAudioData, NULL, &cbCurrentLength);
      if (SUCCEEDED(hr)) {
        if (pAudioData && cbCurrentLength > 0) {
          size_t samples_in_sample = cbCurrentLength / sizeof(int16_t);
          const int16_t* in_samples = (const int16_t*)pAudioData;

          int64_t sample_pts_100ns = llTimestamp;
          if (sample_pts_100ns < decoder->seek_target_100ns) {
            uint64_t delta = (uint64_t)decoder->seek_target_100ns - (uint64_t)sample_pts_100ns;
            uint64_t skip = delta / VW_MF_TICKS_PER_PCM_SAMPLE + (delta % VW_MF_TICKS_PER_PCM_SAMPLE != 0);
            size_t trimmed = skip < samples_in_sample ? (size_t)skip : samples_in_sample;
            in_samples += trimmed;
            samples_in_sample -= trimmed;
            sample_pts_100ns = vw_mf_clock_advance(sample_pts_100ns, trimmed);
          }

          if (total_samples == 0 && samples_in_sample > 0) {
            if (out_pts_us) *out_pts_us = sample_pts_100ns / 10;
            decoder->current_pts_100ns = sample_pts_100ns;
          }

          size_t needed = max_samples - total_samples;
          if (samples_in_sample <= needed) {
            memcpy(out_pcm + total_samples, in_samples, samples_in_sample * sizeof(int16_t));
            total_samples += samples_in_sample;
            decoder->current_pts_100ns = vw_mf_clock_advance(decoder->current_pts_100ns, samples_in_sample);
          } else {
            memcpy(out_pcm + total_samples, in_samples, needed * sizeof(int16_t));
            total_samples += needed;
            decoder->current_pts_100ns = vw_mf_clock_advance(decoder->current_pts_100ns, needed);

            size_t remainder = samples_in_sample - needed;
            if (remainder > decoder->leftover_capacity) {
              size_t new_capacity = decoder->leftover_capacity > 0 ? decoder->leftover_capacity : 4096;
              while (new_capacity < remainder) {
                if (new_capacity > SIZE_MAX / 2) {
                  new_capacity = remainder;
                  break;
                }
                new_capacity *= 2;
              }
              if (new_capacity > SIZE_MAX / sizeof(int16_t)) {
                pBuffer->lpVtbl->Unlock(pBuffer);
                pBuffer->lpVtbl->Release(pBuffer);
                pSample->lpVtbl->Release(pSample);
                return VW_SOURCE_DECODER_READ_ERROR;
              }
              int16_t* new_buffer = (int16_t*)realloc(decoder->leftover_buffer, new_capacity * sizeof(int16_t));
              if (!new_buffer) {
                pBuffer->lpVtbl->Unlock(pBuffer);
                pBuffer->lpVtbl->Release(pBuffer);
                pSample->lpVtbl->Release(pSample);
                return VW_SOURCE_DECODER_READ_ERROR;
              }
              decoder->leftover_buffer = new_buffer;
              decoder->leftover_capacity = new_capacity;
            }
            memcpy(decoder->leftover_buffer, in_samples + needed, remainder * sizeof(int16_t));
            decoder->leftover_count = remainder;
          }
        }
        pBuffer->lpVtbl->Unlock(pBuffer);
      } else {
        pBuffer->lpVtbl->Release(pBuffer);
        pSample->lpVtbl->Release(pSample);
        return VW_SOURCE_DECODER_READ_ERROR;
      }
      pBuffer->lpVtbl->Release(pBuffer);
    } else {
      pSample->lpVtbl->Release(pSample);
      return VW_SOURCE_DECODER_READ_ERROR;
    }
    pSample->lpVtbl->Release(pSample);
  }

  *out_sample_count = total_samples;
  if (total_samples > 0) return VW_SOURCE_DECODER_READ_OK;
  return decoder->eof_reached ? VW_SOURCE_DECODER_READ_EOF : VW_SOURCE_DECODER_READ_AGAIN;
}

int64_t vw_source_decoder_get_duration_us(const vw_source_decoder_t* decoder) {
  return decoder ? decoder->duration_us : -1;
}

void vw_source_decoder_close(vw_source_decoder_t* decoder) {
  if (decoder) {
    if (decoder->p_reader) {
      decoder->p_reader->lpVtbl->Release(decoder->p_reader);
      decoder->p_reader = NULL;
    }
    bool do_uninit = decoder->com_initialized;
    free(decoder->leftover_buffer);
    free(decoder);
    if (do_uninit) CoUninitialize();
  }
}

#endif  // _WIN32
