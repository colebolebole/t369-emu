/* Fake GSM SIM card for the T369 emulator: answers GSM 11.11 commands (CLA A0) from a small
 * in-memory file system. Identity: a T-Mobile USA test card (MCC 310, MNC 260), PIN (CHV1)
 * disabled, empty phone book and SMS store. Updates are kept in memory for the session. */
#include "sim.h"
#include <stdlib.h>
#include <string.h>

enum { TRANSPARENT = 0, LINEAR = 1, CYCLIC = 3 };

typedef struct {
    uint16_t fid, parent;     /* parent = enclosing DF (0 for MF) */
    int is_df;
    int structure, rec_len, size;
    uint8_t *data;
} sim_file;

struct sim_card {
    sim_file files[64]; int nfiles;
    uint16_t cur_df, cur_ef;
    int cur_rec;              /* current record (1-based) for next/previous */
    uint8_t resp[256]; int resp_len;   /* pending GET RESPONSE data */
    unsigned count;
};

static sim_file *find(sim_card *s, uint16_t fid) {
    for (int i = 0; i < s->nfiles; i++) if (s->files[i].fid == fid) return &s->files[i];
    return NULL;
}

static sim_file *add(sim_card *s, uint16_t fid, uint16_t parent, int is_df, int structure, int rec_len, int size,
                     const uint8_t *init, int init_len) {
    sim_file *f = &s->files[s->nfiles++];
    f->fid = fid; f->parent = parent; f->is_df = is_df; f->structure = structure;
    f->rec_len = rec_len; f->size = size;
    if (size) {
        f->data = malloc((size_t)size);
        memset(f->data, 0xFF, (size_t)size);
        if (init) memcpy(f->data, init, (size_t)(init_len < size ? init_len : size));
    }
    return f;
}

/* BCD with swapped nibbles, as GSM stores digits; odd-length IMSI gets the parity nibble. */
static void imsi_bytes(const char *digits, uint8_t out[9]) {
    int n = (int)strlen(digits);
    memset(out, 0xFF, 9);
    out[0] = (uint8_t)((n + 2) / 2);
    out[1] = (uint8_t)(((digits[0] - '0') << 4) | ((n & 1) ? 9 : 1));
    for (int i = 1; i < n; i += 2) {
        int lo = digits[i] - '0', hi = i + 1 < n ? digits[i + 1] - '0' : 0xF;
        out[1 + (i + 1) / 2] = (uint8_t)((hi << 4) | lo);
    }
}
static void swapped_bcd(const char *digits, uint8_t *out, int nbytes) {
    memset(out, 0xFF, (size_t)nbytes);
    for (int i = 0; digits[i] && i / 2 < nbytes; i++) {
        int d = digits[i] - '0';
        if (i & 1) out[i / 2] = (uint8_t)((out[i / 2] & 0x0F) | (d << 4));
        else out[i / 2] = (uint8_t)(0xF0 | d);
    }
}
static void service(uint8_t *sst, int n) {           /* mark service n allocated + activated */
    sst[(n - 1) / 4] |= (uint8_t)(3 << (((n - 1) % 4) * 2));
}

sim_card *sim_create(void) {
    sim_card *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    const uint16_t MF = 0x3F00, GSM = 0x7F20, TEL = 0x7F10;
    add(s, MF, 0, 1, 0, 0, 0, NULL, 0);
    add(s, GSM, MF, 1, 0, 0, 0, NULL, 0);
    add(s, TEL, MF, 1, 0, 0, 0, NULL, 0);

    uint8_t iccid[10]; swapped_bcd("89012600000000000017", iccid, 10);
    add(s, 0x2FE2, MF, 0, TRANSPARENT, 0, 10, iccid, 10);              /* EF_ICCID */
    static const uint8_t elp[] = {'e', 'n'};
    add(s, 0x2F05, MF, 0, TRANSPARENT, 0, 2, elp, 2);                  /* EF_ELP (language) */

    uint8_t imsi[9]; imsi_bytes("310260000000001", imsi);
    add(s, 0x6F07, GSM, 0, TRANSPARENT, 0, 9, imsi, 9);                /* EF_IMSI */
    static const uint8_t ad[] = {0x00, 0x00, 0x00, 0x03};
    add(s, 0x6FAD, GSM, 0, TRANSPARENT, 0, 4, ad, 4);                  /* EF_AD: 3-digit MNC */
    static const uint8_t phase[] = {0x02};
    add(s, 0x6FAE, GSM, 0, TRANSPARENT, 0, 1, phase, 1);               /* EF_Phase: phase 2 */
    uint8_t sst[8] = {0};
    service(sst, 1); service(sst, 2); service(sst, 4); service(sst, 7); service(sst, 9);
    service(sst, 10); service(sst, 12); service(sst, 17);
    add(s, 0x6F38, GSM, 0, TRANSPARENT, 0, 8, sst, 8);                 /* EF_SST */
    static const uint8_t spn[17] = {0x01, 'T', '-', 'M', 'o', 'b', 'i', 'l', 'e', 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    add(s, 0x6F46, GSM, 0, TRANSPARENT, 0, 17, spn, 17);               /* EF_SPN */
    static const uint8_t loci[11] = {0xFF, 0xFF, 0xFF, 0xFF, 0x13, 0x00, 0x62, 0xFF, 0xFE, 0xFF, 0x01};
    add(s, 0x6F7E, GSM, 0, TRANSPARENT, 0, 11, loci, 11);              /* EF_LOCI */
    static const uint8_t kc[9] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x07};
    add(s, 0x6F20, GSM, 0, TRANSPARENT, 0, 9, kc, 9);                  /* EF_Kc */
    static const uint8_t acc[2] = {0x00, 0x01};
    add(s, 0x6F78, GSM, 0, TRANSPARENT, 0, 2, acc, 2);                 /* EF_ACC */
    static const uint8_t hplmn[1] = {0x0A};
    add(s, 0x6F31, GSM, 0, TRANSPARENT, 0, 1, hplmn, 1);               /* EF_HPLMN search period */
    add(s, 0x6F30, GSM, 0, TRANSPARENT, 0, 24, NULL, 0);               /* EF_PLMNsel */
    add(s, 0x6F7B, GSM, 0, TRANSPARENT, 0, 12, NULL, 0);               /* EF_FPLMN */
    static const uint8_t bcch[16] = {0};
    add(s, 0x6F74, GSM, 0, TRANSPARENT, 0, 16, bcch, 16);              /* EF_BCCH */
    add(s, 0x6F05, GSM, 0, TRANSPARENT, 0, 2, elp, 2);                 /* EF_LP */

    add(s, 0x6F3A, TEL, 0, LINEAR, 28, 28 * 50, NULL, 0);              /* EF_ADN: 50 empty entries */
    add(s, 0x6F3B, TEL, 0, LINEAR, 28, 28 * 5, NULL, 0);               /* EF_FDN */
    uint8_t sms[176 * 10]; memset(sms, 0xFF, sizeof sms);
    for (int i = 0; i < 10; i++) sms[i * 176] = 0x00;                  /* record status: free */
    add(s, 0x6F3C, TEL, 0, LINEAR, 176, 176 * 10, sms, (int)sizeof sms);   /* EF_SMS */
    add(s, 0x6F40, TEL, 0, LINEAR, 28, 28, NULL, 0);                   /* EF_MSISDN */
    add(s, 0x6F42, TEL, 0, LINEAR, 40, 40, NULL, 0);                   /* EF_SMSP */
    static const uint8_t smss[2] = {0xFF, 0xFF};
    add(s, 0x6F43, TEL, 0, TRANSPARENT, 0, 2, smss, 2);                /* EF_SMSS */
    add(s, 0x6F44, TEL, 0, CYCLIC, 28, 28 * 5, NULL, 0);               /* EF_LND */
    add(s, 0x6F4A, TEL, 0, LINEAR, 13, 13 * 5, NULL, 0);               /* EF_EXT1 */

    s->cur_df = MF; s->cur_ef = 0;
    return s;
}

void sim_destroy(sim_card *s) {
    if (!s) return;
    for (int i = 0; i < s->nfiles; i++) free(s->files[i].data);
    free(s);
}

int sim_atr(sim_card *s, uint8_t *atr, int max) {
    (void)s;
    /* TS=3B (direct convention), T0=02: no interface bytes (T=0, default speed), 2 historical bytes */
    static const uint8_t a[] = {0x3B, 0x02, 0x14, 0x50};
    int n = (int)sizeof a < max ? (int)sizeof a : max;
    memcpy(atr, a, (size_t)n);
    return n;
}

unsigned sim_count(const sim_card *s) { return s->count; }

static int count_children(sim_card *s, uint16_t df, int want_df) {
    int n = 0;
    for (int i = 0; i < s->nfiles; i++) if (s->files[i].parent == df && s->files[i].is_df == want_df) n++;
    return n;
}

/* GSM 11.11 9.2.1 response to SELECT / STATUS */
static int fci(sim_card *s, sim_file *f, uint8_t *o) {
    memset(o, 0, 22);
    if (f->is_df) {
        o[2] = 0x10; o[3] = 0x00;                   /* free memory */
        o[4] = (uint8_t)(f->fid >> 8); o[5] = (uint8_t)f->fid;
        o[6] = f->fid == 0x3F00 ? 0x01 : 0x02;
        o[12] = 9;                                  /* GSM-specific bytes that follow */
        o[13] = 0x80;                               /* file characteristics: CHV1 disabled */
        o[14] = (uint8_t)count_children(s, f->fid, 1);
        o[15] = (uint8_t)count_children(s, f->fid, 0);
        o[16] = 4;                                  /* number of CHVs/UNBLOCK CHVs */
        o[18] = 0x83; o[19] = 0x8A; o[20] = 0x83; o[21] = 0x8A;   /* initialised, attempts left */
        return 22;
    }
    o[2] = (uint8_t)(f->size >> 8); o[3] = (uint8_t)f->size;
    o[4] = (uint8_t)(f->fid >> 8); o[5] = (uint8_t)f->fid;
    o[6] = 0x04;                                    /* EF */
    o[7] = f->structure == CYCLIC ? 0x40 : 0x00;    /* INCREASE allowed for cyclic */
    o[8] = 0x00; o[9] = 0x00; o[10] = 0x00;         /* access conditions: always */
    o[11] = 0x01;                                   /* not invalidated */
    o[12] = 2;
    o[13] = (uint8_t)f->structure;
    o[14] = (uint8_t)f->rec_len;
    return 15;
}

static uint16_t set_response(sim_card *s, const uint8_t *d, int n) {
    memcpy(s->resp, d, (size_t)n); s->resp_len = n;
    return (uint16_t)(0x9F00 | n);
}

uint16_t sim_command(sim_card *s, const uint8_t h[5], const uint8_t *data, uint8_t *out, int *outlen) {
    uint8_t ins = h[1], p1 = h[2], p2 = h[3];
    int p3 = h[4];
    *outlen = 0;
    s->count++;
    if (h[0] != 0xA0) return 0x6E00;                /* class not supported */
    sim_file *ef = s->cur_ef ? find(s, s->cur_ef) : NULL;
    switch (ins) {
    case 0xA4: {                                    /* SELECT */
        if (!data || p3 < 2) return 0x6700;
        uint16_t fid = (uint16_t)(data[0] << 8 | data[1]);
        sim_file *f = find(s, fid);
        if (!f) return 0x9404;
        uint8_t o[22]; int n = fci(s, f, o);
        if (f->is_df) { s->cur_df = fid; s->cur_ef = 0; } else { s->cur_ef = fid; s->cur_rec = 0; }
        return set_response(s, o, n);
    }
    case 0xC0: {                                    /* GET RESPONSE */
        int n = p3 ? p3 : 256;
        if (!s->resp_len) return 0x6F00;
        if (n > s->resp_len) n = s->resp_len;
        memcpy(out, s->resp, (size_t)n); *outlen = n;
        return 0x9000;
    }
    case 0xF2: {                                    /* STATUS */
        sim_file *df = find(s, s->cur_df);
        uint8_t o[22]; int n = fci(s, df, o);
        if (p3 && p3 < n) n = p3;
        memcpy(out, o, (size_t)n); *outlen = n;
        return 0x9000;
    }
    case 0xB0: case 0xD6: {                         /* READ / UPDATE BINARY */
        if (!ef) return 0x9400;
        if (ef->structure != TRANSPARENT) return 0x9408;
        int off = p1 << 8 | p2, n = p3 ? p3 : 256;
        if (off + n > ef->size) return 0x9402;
        if (ins == 0xB0) { memcpy(out, ef->data + off, (size_t)n); *outlen = n; }
        else if (data) memcpy(ef->data + off, data, (size_t)n);
        return 0x9000;
    }
    case 0xB2: case 0xDC: {                         /* READ / UPDATE RECORD */
        if (!ef) return 0x9400;
        if (ef->structure == TRANSPARENT) return 0x9408;
        int nrec = ef->size / ef->rec_len, rec;
        if (p2 == 0x04) rec = p1;                   /* absolute / current */
        else if (p2 == 0x02) rec = s->cur_rec + 1;  /* next */
        else if (p2 == 0x03) rec = s->cur_rec - 1;  /* previous */
        else return 0x6B00;
        if (p2 == 0x04 && p1 == 0) rec = s->cur_rec;
        if (ef->structure == CYCLIC && ins == 0xDC && p2 == 0x03) rec = 1;
        if (rec < 1 || rec > nrec) return 0x9402;
        if (p3 != ef->rec_len) return (uint16_t)(0x6700 | ef->rec_len);
        s->cur_rec = rec;
        uint8_t *r = ef->data + (rec - 1) * ef->rec_len;
        if (ins == 0xB2) { memcpy(out, r, (size_t)p3); *outlen = p3; }
        else if (data) memcpy(r, data, (size_t)p3);
        return 0x9000;
    }
    case 0xA2:                                      /* SEEK: never found */
        return 0x9404;
    case 0x32:                                      /* INCREASE */
        return 0x9840;
    case 0x88: {                                    /* RUN GSM ALGORITHM: SRES + Kc */
        static const uint8_t r[12] = {0x11, 0x22, 0x33, 0x44, 1, 2, 3, 4, 5, 6, 7, 8};
        return set_response(s, r, 12);
    }
    case 0x20: case 0x24: case 0x26: case 0x28: case 0x2C:   /* CHV verify/change/disable/enable/unblock */
    case 0x04: case 0x44: case 0xFA: case 0x10:   /* invalidate, rehabilitate, sleep, terminal profile */
        return 0x9000;
    case 0xC2: case 0x14: case 0x12:              /* envelope, terminal response, fetch: no toolkit */
        return 0x6F00;
    default:
        return 0x6D00;                             /* instruction not supported */
    }
}
