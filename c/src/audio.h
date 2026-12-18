#ifndef SCREENER_AUDIO_H
#define SCREENER_AUDIO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* 8 kHz G.711 mu-law / A-law */
uint8_t pcm16_to_ulaw(int16_t s);
int16_t ulaw_to_pcm16(uint8_t u);
uint8_t pcm16_to_alaw(int16_t s);
int16_t alaw_to_pcm16(uint8_t a);

void pcm16_to_ulaw_buf(const int16_t *in, uint8_t *out, size_t n);
void ulaw_to_pcm16_buf(const uint8_t *in, int16_t *out, size_t n);
void pcm16_to_alaw_buf(const int16_t *in, uint8_t *out, size_t n);
void alaw_to_pcm16_buf(const uint8_t *in, int16_t *out, size_t n);

/* Pure integer downsamplers (returns number of output samples). */
size_t resample_24k_to_8k(const int16_t *in, size_t in_samples, int16_t *out, size_t out_cap);
size_t resample_16k_to_8k(const int16_t *in, size_t in_samples, int16_t *out, size_t out_cap);

/* Load 8 kHz mu-law or 8/16 kHz mono PCM16 WAV into heap-allocated 8 kHz PCM16 samples. */
bool load_greeting_pcm8k(const char *path, int16_t **out_samples, size_t *out_count);

/* Optional AMR-NB codec (RFC 4867 single/multi-frame packing). */
typedef struct amr_codec amr_codec_t;
amr_codec_t *amr_codec_create(bool octet_aligned, int mode);
void amr_codec_destroy(amr_codec_t *c);
void amr_codec_set_mode(amr_codec_t *c, int mode);
void amr_codec_set_mode_mask(amr_codec_t *c, uint8_t mode_mask);
void amr_codec_set_octet_aligned(amr_codec_t *c, bool octet_aligned);
int amr_encode_rtp(amr_codec_t *c, const int16_t pcm160[160], uint8_t *rtp_out, size_t out_cap);
/* Returns number of 160-sample frames decoded (1..max_frames), or -1 on error. */
int amr_decode_rtp(amr_codec_t *c, const uint8_t *rtp_in, size_t in_len,
                   int16_t *pcm_out, size_t max_frames);

/* Bounded in-RAM mono 8 kHz mu-law WAV recorder for optional Drive upload. */
typedef struct {
    uint8_t *buf;   /* 58-byte mu-law WAV header + mu-law payload */
    size_t cap;
    size_t len;     /* bytes of mu-law payload recorded */
} ulaw_rec_t;

bool ulaw_rec_init(ulaw_rec_t *r, int max_seconds);
void ulaw_rec_append_mix(ulaw_rec_t *r, const int16_t *rx_pcm, const int16_t *tx_pcm, size_t samples);
/* Finalizes 58-byte WAV header in place and returns pointer to complete WAV bytes + size. */
const uint8_t *ulaw_rec_finalize_wav(ulaw_rec_t *r, size_t *out_size);
void ulaw_rec_free(ulaw_rec_t *r);

#endif
