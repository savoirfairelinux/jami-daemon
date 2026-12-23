/*
 * SRTP encryption/decryption
 * Copyright (c) 2012 Martin Storsjo
 *
 * This file is part of Libav.
 *
 * Libav is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * Libav is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with Libav; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

#include <assert.h>
#include <libavutil/common.h>
#include <libavutil/base64.h>
#include <libavutil/aes.h>
#include <libavutil/hmac.h>
#include <libavutil/intreadwrite.h>
#include <libavutil/log.h>
#include <stddef.h>
#include "srtp.h"

#include "connectivity/security/memory.h"

struct SRTPCryptoSuite {
    const char *name;
    int master_key_size;
    int master_salt_size;
    int session_key_size;
    int rtp_hmac_size;
    int rtcp_hmac_size;
};

static const struct SRTPCryptoSuite jami_srtp_suites[] = {
    {"AES_CM_128_HMAC_SHA1_80", 16, SRTP_MASTER_SALT_SIZE, 16, 10, 10},
    {"SRTP_AES128_CM_HMAC_SHA1_80", 16, SRTP_MASTER_SALT_SIZE, 16, 10, 10},
    {"AES_CM_128_HMAC_SHA1_32", 16, SRTP_MASTER_SALT_SIZE, 16, 4, 10},
    {"SRTP_AES128_CM_HMAC_SHA1_32", 16, SRTP_MASTER_SALT_SIZE, 16, 4, 10},
    {"AES_256_CM_HMAC_SHA1_80", 32, SRTP_MASTER_SALT_SIZE, 32, 10, 10},
    {"AES_256_CM_HMAC_SHA1_32", 32, SRTP_MASTER_SALT_SIZE, 32, 4, 10},
};

static const struct SRTPCryptoSuite*
jami_srtp_get_suite(const char *suite)
{
    size_t i;

    for (i = 0; i < FF_ARRAY_ELEMS(jami_srtp_suites); ++i)
        if (!strcmp(suite, jami_srtp_suites[i].name))
            return &jami_srtp_suites[i];

    return NULL;
}

static int
jami_srtp_get_key_bits(int key_size)
{
    return key_size > 0 ? key_size * 8 : 128;
}

void jami_srtp_free(struct SRTPContext *s)
{
    uint8_t zero_buffer[32] = {0}; // WARNING: must be long enough to handle any key length
    static_assert(sizeof(zero_buffer) >= sizeof(s->master_key), "");
    static_assert(sizeof(zero_buffer) >= sizeof(s->rtp_key), "");
    static_assert(sizeof(zero_buffer) >= sizeof(s->rtp_auth), "");

    if (!s)
        return;
    // aes and hmac have an opaque pointer type.
    // No API to safely erase them, so just re-init with "dummy keys" to sanitize them
    if (s->aes) {
        av_aes_init(s->aes, zero_buffer, jami_srtp_get_key_bits(s->session_key_size), 0);
        av_freep((void*)&s->aes);
    }
    if (s->hmac) {
        av_hmac_init(s->hmac, zero_buffer, sizeof(s->rtp_auth));
        av_hmac_free(s->hmac);
    }
    jami_secure_memzero(s, sizeof(*s));
}

static void encrypt_counter(struct AVAES *aes, uint8_t *iv, uint8_t *outbuf,
                            int outlen)
{
    int i, j, outpos;
    for (i = 0, outpos = 0; outpos < outlen; i++) {
        uint8_t keystream[16];
        AV_WB16(&iv[14], i);
        av_aes_crypt(aes, keystream, iv, 1, NULL, 0);
        for (j = 0; j < 16 && outpos < outlen; j++, outpos++)
            outbuf[outpos] ^= keystream[j];
    }
}

static void derive_key(struct AVAES *aes, const uint8_t *salt, int label,
                       uint8_t *out, int outlen)
{
    uint8_t input[16] = { 0 };
    memcpy(input, salt, 14);
    // Key derivation rate assumed to be zero
    input[14 - 7] ^= label;
    memset(out, 0, outlen);
    encrypt_counter(aes, input, out, outlen);
}

int jami_srtp_set_crypto(struct SRTPContext *s, const char *suite,
                       const char *params)
{
    uint8_t buf[SRTP_MAX_MASTER_KEY_SIZE + SRTP_MASTER_SALT_SIZE];
    const struct SRTPCryptoSuite *suite_def;
    int expected_params_size;

    jami_srtp_free(s);

    // RFC 4568 and RFC 6188.
    suite_def = jami_srtp_get_suite(suite);
    if (!suite_def) {
        av_log(NULL, AV_LOG_WARNING, "SRTP Crypto suite %s not supported\n",
                                     suite);
        return AVERROR(EINVAL);
    }

    s->rtp_hmac_size = suite_def->rtp_hmac_size;
    s->rtcp_hmac_size = suite_def->rtcp_hmac_size;
    s->master_key_size = suite_def->master_key_size;
    s->master_salt_size = suite_def->master_salt_size;
    s->session_key_size = suite_def->session_key_size;

    expected_params_size = s->master_key_size + s->master_salt_size;
    if (av_base64_decode(buf, params, sizeof(buf)) != expected_params_size) {
        av_log(NULL, AV_LOG_WARNING, "Incorrect amount of SRTP params\n");
        jami_secure_memzero(buf, sizeof(buf));
        return AVERROR(EINVAL);
    }
    // MKI and lifetime not handled yet
    s->aes  = av_aes_alloc();
    s->hmac = av_hmac_alloc(AV_HMAC_SHA1);
    if (!s->aes || !s->hmac) {
        jami_secure_memzero(buf, sizeof(buf));
        jami_srtp_free(s);
        return AVERROR(ENOMEM);
    }
    memcpy(s->master_key, buf, s->master_key_size);
    memcpy(s->master_salt, buf + s->master_key_size, s->master_salt_size);
    jami_secure_memzero(buf, sizeof(buf));

    // RFC 3711 and RFC 6188.
    av_aes_init(s->aes, s->master_key, jami_srtp_get_key_bits(s->master_key_size), 0);

    derive_key(s->aes, s->master_salt, 0x00, s->rtp_key, s->session_key_size);
    derive_key(s->aes, s->master_salt, 0x02, s->rtp_salt, sizeof(s->rtp_salt));
    derive_key(s->aes, s->master_salt, 0x01, s->rtp_auth, sizeof(s->rtp_auth));

    derive_key(s->aes, s->master_salt, 0x03, s->rtcp_key, s->session_key_size);
    derive_key(s->aes, s->master_salt, 0x05, s->rtcp_salt, sizeof(s->rtcp_salt));
    derive_key(s->aes, s->master_salt, 0x04, s->rtcp_auth, sizeof(s->rtcp_auth));
    return 0;
}

static void create_iv(uint8_t *iv, const uint8_t *salt, uint64_t index,
                      uint32_t ssrc)
{
    uint8_t indexbuf[8];
    int i;
    memset(iv, 0, 16);
    AV_WB32(&iv[4], ssrc);
    AV_WB64(indexbuf, index);
    for (i = 0; i < 8; i++) // index << 16
        iv[6 + i] ^= indexbuf[i];
    for (i = 0; i < 14; i++)
        iv[i] ^= salt[i];
    jami_secure_memzero(indexbuf, sizeof(indexbuf));
}

/* RFC 3711 section 3.3.2: reject indexes already received or too old */
static int replay_check(const struct SRTPReplayList *r, uint64_t index)
{
    uint64_t diff;
    if (!r->initialized || index > r->highest)
        return 1;
    diff = r->highest - index;
    if (diff >= SRTP_REPLAY_WINDOW_SIZE)
        return 0;
    return !(r->bitmap[diff / 64] & ((uint64_t)1 << (diff % 64)));
}

/* Only call once the packet is authenticated */
static void replay_update(struct SRTPReplayList *r, uint64_t index)
{
    uint64_t diff;
    int i;
    if (!r->initialized || index > r->highest) {
        uint64_t shift = r->initialized ? index - r->highest : SRTP_REPLAY_WINDOW_SIZE;
        if (shift >= SRTP_REPLAY_WINDOW_SIZE) {
            memset(r->bitmap, 0, sizeof(r->bitmap));
        } else {
            /* Slide the window up by `shift` bits */
            for (i = SRTP_REPLAY_WINDOW_WORDS - 1; i >= 0; i--) {
                int from = i - (int)(shift / 64);
                uint64_t v = from >= 0 ? r->bitmap[from] << (shift % 64) : 0;
                if (shift % 64 && from - 1 >= 0)
                    v |= r->bitmap[from - 1] >> (64 - shift % 64);
                r->bitmap[i] = v;
            }
        }
        r->highest = index;
        r->initialized = 1;
        r->bitmap[0] |= 1;
        return;
    }
    diff = r->highest - index;
    r->bitmap[diff / 64] |= (uint64_t)1 << (diff % 64);
}

int jami_srtp_decrypt(struct SRTPContext *s, uint8_t *buf, int *lenptr)
{
    uint8_t iv[16] = { 0 }, hmac[20];
    int len = *lenptr;
    int seq_largest = 0;
    uint32_t ssrc, roc = 0;
    uint64_t index = 0;
    int rtcp, hmac_size;
    struct SRTPReplayList *replay;

    /* Nothing is handed out unless the packet is fully authenticated */
    *lenptr = 0;

    if (len < 2)
        return AVERROR_INVALIDDATA;

    rtcp = RTP_PT_IS_RTCP(buf[1]);
    hmac_size = rtcp ? s->rtcp_hmac_size : s->rtp_hmac_size;
    replay = rtcp ? &s->rtcp_replay : &s->rtp_replay;

    /* Fixed header (+ SRTCP index) and authentication tag */
    if (len < (rtcp ? 8 + 4 : 12) + hmac_size)
        return AVERROR_INVALIDDATA;

    // Authentication HMAC
    av_hmac_init(s->hmac, rtcp ? s->rtcp_auth : s->rtp_auth, sizeof(s->rtp_auth));
    // If MKI is used, this should exclude the MKI as well
    av_hmac_update(s->hmac, buf, len - hmac_size);

    if (!rtcp) {
        int seq = AV_RB16(buf + 2);
        uint32_t v;
        uint8_t rocbuf[4];

        // RFC 3711 section 3.3.1, appendix A
        seq_largest = s->seq_initialized ? s->seq_largest : seq;
        v = roc = s->roc;
        if (seq_largest < 32768) {
            if (seq - seq_largest > 32768)
                v = roc - 1;
        } else {
            if (seq_largest - 32768 > seq)
                v = roc + 1;
        }
        if (v == roc) {
            seq_largest = FFMAX(seq_largest, seq);
        } else if (v == roc + 1) {
            seq_largest = seq;
            roc = v;
        }
        index = seq + (((uint64_t)v) << 16);

        AV_WB32(rocbuf, roc);
        av_hmac_update(s->hmac, rocbuf, 4);
    } else {
        index = AV_RB32(buf + len - hmac_size - 4) & 0x7fffffff;
    }

    if (!replay_check(replay, index)) {
        av_log(NULL, AV_LOG_DEBUG, "SRTP replayed packet\n");
        return AVERROR_INVALIDDATA;
    }

    av_hmac_final(s->hmac, hmac, sizeof(hmac));
    if (memcmp(hmac, buf + len - hmac_size, hmac_size)) {
        av_log(NULL, AV_LOG_WARNING, "HMAC mismatch\n");
        return AVERROR_INVALIDDATA;
    }

    len -= hmac_size;

    if (rtcp) {
        uint32_t srtcp_index = AV_RB32(buf + len - 4);
        len -= 4;

        ssrc = AV_RB32(buf + 4);

        buf += 8;
        len -= 8;
        replay_update(replay, index);
        *lenptr = len + 8;
        if (!(srtcp_index & 0x80000000))
            return 0;
    } else {
        int ext, csrc;
        int payload_start;

        csrc = buf[0] & 0x0f;
        ext  = buf[0] & 0x10;
        ssrc = AV_RB32(buf + 8);

        payload_start = 12 + 4 * csrc;
        if (len < payload_start)
            return AVERROR_INVALIDDATA;

        if (ext) {
            if (len < payload_start + 4)
                return AVERROR_INVALIDDATA;
            ext = (AV_RB16(buf + payload_start + 2) + 1) * 4;
            if (len < payload_start + ext)
                return AVERROR_INVALIDDATA;
            payload_start += ext;
        }

        /* Authenticated and well-formed: commit the receiver state */
        s->seq_initialized = 1;
        s->seq_largest     = seq_largest;
        s->roc             = roc;
        replay_update(replay, index);
        *lenptr = len;

        buf += payload_start;
        len -= payload_start;
    }

    create_iv(iv, rtcp ? s->rtcp_salt : s->rtp_salt, index, ssrc);
    av_aes_init(s->aes, rtcp ? s->rtcp_key : s->rtp_key, jami_srtp_get_key_bits(s->session_key_size), 0);
    encrypt_counter(s->aes, iv, buf, len);

    return 0;
}

int jami_srtp_encrypt(struct SRTPContext *s, const uint8_t *in, int len,
                    uint8_t *out, int outlen)
{
    uint8_t iv[16] = { 0 }, hmac[20];
    uint64_t index;
    uint32_t ssrc;
    int rtcp, hmac_size, padding;
    uint8_t *buf;

    if (len < 8)
        return AVERROR_INVALIDDATA;

    rtcp = RTP_PT_IS_RTCP(in[1]);
    hmac_size = rtcp ? s->rtcp_hmac_size : s->rtp_hmac_size;
    padding = hmac_size;
    if (rtcp)
        padding += 4; // For the RTCP index

    if (len + padding > outlen)
        return 0;

    memcpy(out, in, len);
    buf = out;

    if (rtcp) {
        ssrc = AV_RB32(buf + 4);
        index = s->rtcp_index++;

        buf += 8;
        len -= 8;
    } else {
        int ext, csrc;
        int seq = AV_RB16(buf + 2);

        if (len < 12)
            return AVERROR_INVALIDDATA;

        ssrc = AV_RB32(buf + 8);

        if (seq < s->seq_largest)
            s->roc++;
        s->seq_largest = seq;
        index = seq + (((uint64_t)s->roc) << 16);

        csrc = buf[0] & 0x0f;
        ext = buf[0] & 0x10;

        buf += 12;
        len -= 12;

        buf += (ptrdiff_t)4 * csrc;
        len -= 4 * csrc;
        if (len < 0)
            return AVERROR_INVALIDDATA;

        if (ext) {
            if (len < 4)
                return AVERROR_INVALIDDATA;
            ext = (AV_RB16(buf + 2) + 1) * 4;
            if (len < ext)
                return AVERROR_INVALIDDATA;
            len -= ext;
            buf += ext;
        }
    }

    create_iv(iv, rtcp ? s->rtcp_salt : s->rtp_salt, index, ssrc);
    av_aes_init(s->aes, rtcp ? s->rtcp_key : s->rtp_key, jami_srtp_get_key_bits(s->session_key_size), 0);
    encrypt_counter(s->aes, iv, buf, len);

    if (rtcp) {
        AV_WB32(buf + len, 0x80000000 | index);
        len += 4;
    }

    av_hmac_init(s->hmac, rtcp ? s->rtcp_auth : s->rtp_auth, sizeof(s->rtp_auth));
    av_hmac_update(s->hmac, out, buf + len - out);
    if (!rtcp) {
        uint8_t rocbuf[4];
        AV_WB32(rocbuf, s->roc);
        av_hmac_update(s->hmac, rocbuf, 4);
    }
    av_hmac_final(s->hmac, hmac, sizeof(hmac));

    memcpy(buf + len, hmac, hmac_size);
    len += hmac_size;
    return (int)(buf + len - out);
}
