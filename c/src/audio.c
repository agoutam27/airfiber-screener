#include "audio.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef HAVE_AMR
#include <opencore-amrnb/interf_dec.h>
#include <opencore-amrnb/interf_enc.h>
#endif

/* --- ITU-T G.711 mu-law & A-law --- */
uint8_t pcm16_to_ulaw(int16_t s) {
    int sign = (s >> 8) & 0x80;
    int pcm = sign ? -s : s;
    if (pcm > 32635) pcm = 32635;
    pcm += 0x84;
    int exp = 7;
    for (int mask = 0x4000; (pcm & mask) == 0 && exp > 0; exp--, mask >>= 1) {}
    int mant = (pcm >> (exp + 3)) & 0x0F;
    return (uint8_t)(~(sign | (exp << 4) | mant));
}

int16_t ulaw_to_pcm16(uint8_t u) {
    u = (uint8_t)~u;
    int sign = u & 0x80;
    int exp = (u >> 4) & 0x07;
    int mant = u & 0x0F;
    int val = ((mant << 3) + 0x84) << exp;
    val -= 0x84;
    return (int16_t)(sign ? -val : val);
}

uint8_t pcm16_to_alaw(int16_t s) {
    int mask, seg;
    int pcm = s;
    if (pcm >= 0) {
        mask = 0xD5;
    } else {
        mask = 0x55;
        pcm = -pcm - 1;
    }
    if (pcm > 32767) pcm = 32767;
    if (pcm < 256) {
        return (uint8_t)((pcm >> 4) ^ mask);
    }
    seg = 1;
    for (int m = 0x200; seg < 7 && pcm >= m; seg++, m <<= 1) {}
    int aval = (seg << 4) | ((pcm >> (seg + 3)) & 0x0F);
    return (uint8_t)(aval ^ mask);
}

int16_t alaw_to_pcm16(uint8_t a) {
    a ^= 0x55;
    int t = (a & 0x0F) << 4;
    int seg = (a & 0x70) >> 4;
    if (seg == 0) t += 8;
    else if (seg == 1) t += 0x108;
    else { t += 0x108; t <<= (seg - 1); }
    return (int16_t)((a & 0x80) ? t : -t);
}

static int16_t g_ulaw_lut[256];
static int16_t g_alaw_lut[256];
static bool g_luts_ready = false;

static void ensure_g711_luts(void) {
    if (g_luts_ready) return;
    for (int i = 0; i < 256; i++) {
        g_ulaw_lut[i] = ulaw_to_pcm16((uint8_t)i);
        g_alaw_lut[i] = alaw_to_pcm16((uint8_t)i);
    }
    g_luts_ready = true;
}

void pcm16_to_ulaw_buf(const int16_t *in, uint8_t *out, size_t n) {
    for (size_t i = 0; i < n; i++) out[i] = pcm16_to_ulaw(in[i]);
}

void ulaw_to_pcm16_buf(const uint8_t *in, int16_t *out, size_t n) {
    ensure_g711_luts();
    for (size_t i = 0; i < n; i++) out[i] = g_ulaw_lut[in[i]];
}

void pcm16_to_alaw_buf(const int16_t *in, uint8_t *out, size_t n) {
    for (size_t i = 0; i < n; i++) out[i] = pcm16_to_alaw(in[i]);
}

void alaw_to_pcm16_buf(const uint8_t *in, int16_t *out, size_t n) {
    ensure_g711_luts();
    for (size_t i = 0; i < n; i++) out[i] = g_alaw_lut[in[i]];
}

size_t resample_24k_to_8k(const int16_t *in, size_t in_samples, int16_t *out, size_t out_cap) {
    size_t n = in_samples / 3;
    if (n > out_cap) n = out_cap;
    for (size_t i = 0; i < n; i++) {
        int32_t sum = (int32_t)in[i * 3] + (int32_t)in[i * 3 + 1] + (int32_t)in[i * 3 + 2];
        out[i] = (int16_t)(sum / 3);
    }
    return n;
}

size_t resample_16k_to_8k(const int16_t *in, size_t in_samples, int16_t *out, size_t out_cap) {
    size_t n = in_samples / 2;
    if (n > out_cap) n = out_cap;
    for (size_t i = 0; i < n; i++) {
        int32_t sum = (int32_t)in[i * 2] + (int32_t)in[i * 2 + 1];
        out[i] = (int16_t)(sum / 2);
    }
    return n;
}

static uint16_t rd_le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

bool load_greeting_pcm8k(const char *path, int16_t **out_samples, size_t *out_count) {
    if (!path || !*path) return false;
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return false; }
    long fsz = ftell(f);
    if (fsz < 44 || fsz > 2 * 1024 * 1024 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return false;
    }

    uint8_t *raw = malloc((size_t)fsz);
    if (!raw) { fclose(f); return false; }
    size_t got = fread(raw, 1, (size_t)fsz, f);
    fclose(f);
    if (got < 44 || memcmp(raw, "RIFF", 4) != 0 || memcmp(raw + 8, "WAVE", 4) != 0) {
        free(raw);
        return false;
    }

    uint16_t fmt_tag = 0, channels = 0, bits = 0;
    uint32_t rate = 0;
    const uint8_t *data_ptr = NULL;
    uint32_t data_bytes = 0;

    size_t pos = 12;
    while (got - pos >= 8) {
        const uint8_t *ck = raw + pos;
        uint32_t cksz = rd_le32(ck + 4);
        pos += 8;
        if (cksz > got - pos) break;
        if (memcmp(ck, "fmt ", 4) == 0 && cksz >= 16) {
            fmt_tag = rd_le16(raw + pos);
            channels = rd_le16(raw + pos + 2);
            rate = rd_le32(raw + pos + 4);
            bits = rd_le16(raw + pos + 14);
        } else if (memcmp(ck, "data", 4) == 0) {
            data_ptr = raw + pos;
            data_bytes = cksz;
        }
        size_t adv = (size_t)cksz + (cksz & 1U);
        if (adv > got - pos) break;
        pos += adv;
    }

    if (!data_ptr || channels != 1) { free(raw); return false; }

    /* Support 8 kHz mono mu-law WAV (fmt_tag=7, bits=8) */
    if (fmt_tag == 7 && bits == 8 && rate == 8000) {
        int16_t *dst = malloc((data_bytes > 0 ? data_bytes : 1) * sizeof(int16_t));
        if (!dst) { free(raw); return false; }
        ulaw_to_pcm16_buf(data_ptr, dst, data_bytes);
        free(raw);
        *out_samples = dst;
        *out_count = data_bytes;
        return true;
    }

    if (fmt_tag != 1 || bits != 16 || (rate != 8000 && rate != 16000)) {
        free(raw);
        return false;
    }

    size_t in_samples = data_bytes / 2;
    if (rate == 8000) {
        int16_t *dst = malloc((in_samples > 0 ? in_samples : 1) * sizeof(int16_t));
        if (!dst) { free(raw); return false; }
        for (size_t i = 0; i < in_samples; i++) dst[i] = (int16_t)rd_le16(data_ptr + i * 2);
        free(raw);
        *out_samples = dst;
        *out_count = in_samples;
        return true;
    }

    size_t out_n = in_samples / 2;
    int16_t *dst = malloc((out_n > 0 ? out_n : 1) * sizeof(int16_t));
    if (!dst) { free(raw); return false; }
    for (size_t i = 0; i < out_n; i++) {
        int32_t s0 = (int16_t)rd_le16(data_ptr + i * 4);
        int32_t s1 = (int16_t)rd_le16(data_ptr + i * 4 + 2);
        dst[i] = (int16_t)((s0 + s1) / 2);
    }
    free(raw);
    *out_samples = dst;
    *out_count = out_n;
    return true;
}

/* --- AMR-NB (RFC 4867) --- */
#ifdef HAVE_AMR
static const uint8_t amr_nb_bytes[9] = {12, 13, 15, 17, 19, 20, 26, 31, 5};
static const uint16_t amr_nb_bits[9] = {95, 103, 118, 134, 148, 159, 204, 244, 39};

struct amr_codec {
    void *enc;
    void *dec;
    bool octet_aligned;
    int mode;
    uint8_t mode_mask;
};

amr_codec_t *amr_codec_create(bool octet_aligned, int mode) {
    amr_codec_t *c = calloc(1, sizeof(amr_codec_t));
    if (!c) return NULL;
    c->enc = Encoder_Interface_init(0);
    c->dec = Decoder_Interface_init();
    if (!c->enc || !c->dec) {
        amr_codec_destroy(c);
        return NULL;
    }
    c->octet_aligned = octet_aligned;
    c->mode = (mode >= 0 && mode <= 7) ? mode : 7;
    c->mode_mask = 0xFF;
    return c;
}

void amr_codec_destroy(amr_codec_t *c) {
    if (!c) return;
    if (c->enc) Encoder_Interface_exit(c->enc);
    if (c->dec) Decoder_Interface_exit(c->dec);
    free(c);
}

void amr_codec_set_mode(amr_codec_t *c, int mode) {
    if (c && mode >= 0 && mode <= 7) c->mode = mode;
}

void amr_codec_set_mode_mask(amr_codec_t *c, uint8_t mode_mask) {
    if (c) c->mode_mask = mode_mask ? mode_mask : 0xFF;
}

void amr_codec_set_octet_aligned(amr_codec_t *c, bool octet_aligned) {
    if (c) c->octet_aligned = octet_aligned;
}

int amr_encode_rtp(amr_codec_t *c, const int16_t pcm160[160], uint8_t *rtp_out, size_t out_cap) {
    if (!c || !c->enc || !rtp_out || out_cap < 36) return -1;
    uint8_t if1[34];
    int n = Encoder_Interface_Encode(c->enc, (enum Mode)c->mode, pcm160, if1, 0);
    if (n <= 0) return -1;

    uint8_t ft = (uint8_t)((if1[0] >> 3) & 0x0F);
    uint8_t q  = (uint8_t)((if1[0] >> 2) & 0x01);
    if (ft > 8 && ft != 15) return -1;

    if (ft == 15) {
        if (c->octet_aligned) {
            rtp_out[0] = 0xF0;
            rtp_out[1] = (uint8_t)((ft << 3) | (q << 2));
            return 2;
        }
        rtp_out[0] = (uint8_t)(0xF0 | (((ft << 1) | q) >> 2));
        rtp_out[1] = (uint8_t)((((ft << 1) | q) & 0x03) << 6);
        return 2;
    }

    uint8_t flen = amr_nb_bytes[ft];
    if ((size_t)n < (size_t)(1 + flen)) return -1;

    if (c->octet_aligned) {
        if (out_cap < (size_t)(2 + flen)) return -1;
        rtp_out[0] = 0xF0;
        rtp_out[1] = (uint8_t)((ft << 3) | (q << 2));
        memcpy(rtp_out + 2, if1 + 1, flen);
        return 2 + flen;
    }

    uint16_t nbits = amr_nb_bits[ft];
    size_t total_bits = 10 + nbits;
    size_t total_bytes = (total_bits + 7) / 8;
    if (out_cap < total_bytes) return -1;
    memset(rtp_out, 0, total_bytes);

    uint8_t toc = (uint8_t)((ft << 1) | q);
    rtp_out[0] = (uint8_t)(0xF0 | (toc >> 2));
    rtp_out[1] = (uint8_t)((toc & 0x03) << 6);
    for (uint8_t i = 0; i < flen; i++) {
        uint8_t b = if1[1 + i];
        rtp_out[1 + i] |= (uint8_t)(b >> 2);
        if ((size_t)(2 + i) < total_bytes) {
            rtp_out[2 + i] |= (uint8_t)(b << 6);
        }
    }
    return (int)total_bytes;
}

static bool read_bit(const uint8_t *buf, size_t total_bits, size_t bit_idx, uint8_t *out) {
    if (bit_idx >= total_bits) return false;
    *out = (uint8_t)((buf[bit_idx >> 3] >> (7 - (bit_idx & 7))) & 1U);
    return true;
}

int amr_decode_rtp(amr_codec_t *c, const uint8_t *rtp_in, size_t in_len,
                   int16_t *pcm_out, size_t max_frames) {
    if (!c || !c->dec || !rtp_in || in_len < 2 || !pcm_out || max_frames == 0) return -1;

    uint8_t cmr = (uint8_t)((rtp_in[0] >> 4) & 0x0F);
    if (cmr <= 7 && (c->mode_mask & (1U << cmr))) {
        c->mode = cmr;
    }

    uint8_t fts[8];
    uint8_t qs[8];
    size_t nframes = 0;
    size_t max_nf = max_frames < 8 ? max_frames : 8;

    if (c->octet_aligned) {
        size_t pos = 1;
        while (pos < in_len && nframes < max_nf) {
            uint8_t toc = rtp_in[pos++];
            bool fbit = (toc & 0x80) != 0;
            fts[nframes] = (uint8_t)((toc >> 3) & 0x0F);
            qs[nframes] = (uint8_t)((toc >> 2) & 0x01);
            nframes++;
            if (!fbit) break;
        }
        if (nframes == 0) return -1;
        for (size_t k = 0; k < nframes; k++) {
            uint8_t ft = fts[k];
            if (ft == 14 || ft == 15) {
                memset(pcm_out + k * 160, 0, 160 * sizeof(int16_t));
                continue;
            }
            if (ft > 8) return -1;
            uint8_t flen = amr_nb_bytes[ft];
            if (flen > in_len - pos) return -1;
            uint8_t if1[34] = {0};
            if1[0] = (uint8_t)((ft << 3) | (qs[k] << 2));
            memcpy(if1 + 1, rtp_in + pos, flen);
            pos += flen;
            Decoder_Interface_Decode(c->dec, if1, pcm_out + k * 160, 0);
        }
        return (int)nframes;
    }

    /* Bandwidth-efficient */
    size_t total_bits = in_len * 8;
    size_t bit_pos = 4; /* after 4-bit CMR */
    while (nframes < max_nf) {
        uint8_t toc = 0;
        for (int b = 0; b < 6; b++) {
            uint8_t bit = 0;
            if (!read_bit(rtp_in, total_bits, bit_pos++, &bit)) return -1;
            toc = (uint8_t)((toc << 1) | bit);
        }
        bool fbit = (toc & 0x20) != 0;
        fts[nframes] = (uint8_t)((toc >> 1) & 0x0F);
        qs[nframes] = (uint8_t)(toc & 0x01);
        nframes++;
        if (!fbit) break;
    }
    if (nframes == 0) return -1;

    for (size_t k = 0; k < nframes; k++) {
        uint8_t ft = fts[k];
        if (ft == 14 || ft == 15) {
            memset(pcm_out + k * 160, 0, 160 * sizeof(int16_t));
            continue;
        }
        if (ft > 8) return -1;
        uint16_t nbits = amr_nb_bits[ft];
        if (nbits > total_bits - bit_pos) return -1;
        uint8_t if1[34] = {0};
        if1[0] = (uint8_t)((ft << 3) | (qs[k] << 2));
        for (uint16_t i = 0; i < nbits; i++) {
            uint8_t bit = 0;
            read_bit(rtp_in, total_bits, bit_pos++, &bit);
            if (bit) if1[1 + (i >> 3)] |= (uint8_t)(1U << (7 - (i & 7)));
        }
        Decoder_Interface_Decode(c->dec, if1, pcm_out + k * 160, 0);
    }
    return (int)nframes;
}
#else
struct amr_codec { int unused; };
amr_codec_t *amr_codec_create(bool o, int m) { (void)o; (void)m; return NULL; }
void amr_codec_destroy(amr_codec_t *c) { (void)c; }
void amr_codec_set_mode(amr_codec_t *c, int m) { (void)c; (void)m; }
void amr_codec_set_mode_mask(amr_codec_t *c, uint8_t m) { (void)c; (void)m; }
void amr_codec_set_octet_aligned(amr_codec_t *c, bool o) { (void)c; (void)o; }
int amr_encode_rtp(amr_codec_t *c, const int16_t p[160], uint8_t *r, size_t n) { (void)c; (void)p; (void)r; (void)n; return -1; }
int amr_decode_rtp(amr_codec_t *c, const uint8_t *r, size_t n, int16_t *p, size_t m) { (void)c; (void)r; (void)n; (void)p; (void)m; return -1; }
#endif

/* --- Bounded RAM mu-law WAV recorder (58-byte header + 8 kHz mono mu-law) --- */
#define ULAW_WAV_HDR 58

bool ulaw_rec_init(ulaw_rec_t *r, int max_seconds) {
    memset(r, 0, sizeof(*r));
    if (max_seconds <= 0) return false;
    size_t cap = ULAW_WAV_HDR + (size_t)max_seconds * 8000;
    r->buf = malloc(cap);
    if (!r->buf) return false;
    r->cap = cap;
    r->len = 0;
    return true;
}

void ulaw_rec_append_mix(ulaw_rec_t *r, const int16_t *rx_pcm, const int16_t *tx_pcm, size_t samples) {
    if (!r || !r->buf) return;
    size_t room = (r->cap - ULAW_WAV_HDR) - r->len;
    if (samples > room) samples = room;
    uint8_t *dst = r->buf + ULAW_WAV_HDR + r->len;
    for (size_t i = 0; i < samples; i++) {
        int32_t m = (rx_pcm ? (int32_t)rx_pcm[i] : 0) + (tx_pcm ? (int32_t)tx_pcm[i] : 0);
        if (m > 32767) m = 32767;
        if (m < -32768) m = -32768;
        dst[i] = pcm16_to_ulaw((int16_t)m);
    }
    r->len += samples;
}

static void wr_le16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

const uint8_t *ulaw_rec_finalize_wav(ulaw_rec_t *r, size_t *out_size) {
    if (!r || !r->buf) { if (out_size) *out_size = 0; return NULL; }
    uint32_t data_sz = (uint32_t)r->len;
    uint8_t *h = r->buf;
    memcpy(h + 0, "RIFF", 4);
    wr_le32(h + 4, (uint32_t)(ULAW_WAV_HDR - 8 + data_sz));
    memcpy(h + 8, "WAVEfmt ", 8);
    wr_le32(h + 16, 18);
    wr_le16(h + 20, 7);      /* WAVE_FORMAT_MULAW */
    wr_le16(h + 22, 1);
    wr_le32(h + 24, 8000);
    wr_le32(h + 28, 8000);
    wr_le16(h + 32, 1);
    wr_le16(h + 34, 8);
    wr_le16(h + 36, 0);
    memcpy(h + 38, "fact", 4);
    wr_le32(h + 42, 4);
    wr_le32(h + 46, data_sz);
    memcpy(h + 50, "data", 4);
    wr_le32(h + 54, data_sz);
    if (out_size) *out_size = ULAW_WAV_HDR + data_sz;
    return r->buf;
}

void ulaw_rec_free(ulaw_rec_t *r) {
    if (!r) return;
    free(r->buf);
    r->buf = NULL;
    r->cap = r->len = 0;
}
