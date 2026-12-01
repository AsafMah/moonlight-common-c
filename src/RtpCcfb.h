#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

// One video SSRC (0) per GameStream session. An encrypted, unsequenced
// control message carries exactly one RFC 8888 packet with one report block.
#define SS_VIDEO_CCFB_PTYPE 0x55F0
#define CCFB_MAX_BYTES 1000
#define CCFB_MAX_METRICS ((CCFB_MAX_BYTES - 20) / 2)
#define CCFB_HISTORY 4096
#define CCFB_INTERVAL_MS 25

#define CCFB_HOST_ATTRIBUTE "x-ss-video.ccfbVersion"
#define CCFB_CLIENT_ATTRIBUTE "x-ml-video.ccfbVersion"

// Odd metric counts consume the same space as the next even count.
static inline unsigned ccfbMetricLimit(size_t mtu, size_t overhead) {
    if (mtu <= overhead || mtu - overhead < 24) return 0;
    size_t budget = mtu - overhead;
    if (budget > CCFB_MAX_BYTES) budget = CCFB_MAX_BYTES;
    return (unsigned)((budget - 20) / 4 * 2);
}

static inline bool ccfbOffered(const char* sdp) {
    const char line[] = "a=" CCFB_HOST_ATTRIBUTE ":1";
    while (sdp && *sdp) {
        size_t len = strcspn(sdp, "\r\n");
        if (len == sizeof(line) - 1 && !memcmp(sdp, line, len)) return true;
        sdp += len;
        sdp += strspn(sdp, "\r\n");
    }
    return false;
}

static inline uint16_t ccfbRead16(const uint8_t* p) {
    return (uint16_t)((p[0] << 8) | p[1]);
}
static inline uint32_t ccfbRead32(const uint8_t* p) {
    return ((uint32_t)ccfbRead16(p) << 16) | ccfbRead16(p + 2);
}
static inline void ccfbPut16(uint8_t* p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}
static inline void ccfbPut32(uint8_t* p, uint32_t v) {
    ccfbPut16(p, (uint16_t)(v >> 16));
    ccfbPut16(p + 2, (uint16_t)v);
}

typedef struct {
    int64_t seq;
    uint64_t arrivalUs;
    uint8_t ecn;
} CCFB_SAMPLE;

typedef struct {
    int64_t begin, end;
} CCFB_RANGE;

// A late packet only needs to correct its neighborhood. One extra slot
// covers a history window whose ends fall in two partial blocks.
#define CCFB_REPAIR_BLOCK 64
#define CCFB_REPAIR_SLOTS (CCFB_HISTORY / CCFB_REPAIR_BLOCK + 1)

typedef struct {
    CCFB_SAMPLE samples[CCFB_HISTORY];
    int64_t highest, earliest, nextReport;
    uint32_t highestFrame;
    CCFB_RANGE repairs[CCFB_REPAIR_SLOTS];
    unsigned repairCursor;
} CCFB_RECEIVER;

static inline void ccfbRecord(CCFB_RECEIVER* state, uint16_t wireSeq, uint32_t frame, uint64_t us, uint8_t ecn) {
    int64_t seq = 65536 + (int32_t)wireSeq;
    if (!state->highest) {
        state->earliest = state->nextReport = seq;
    }
    else {
        int delta = (int16_t)(wireSeq - (uint16_t)state->highest);
        // Sunshine stamps every shard (including parity) with its frame.
        // This disambiguates an outage spanning half the RTP sequence space
        // from genuinely reordered shards, including across a frame-ID wrap.
        int32_t frameDelta = (int32_t)(frame - state->highestFrame);
        if (frameDelta > 0 && delta <= 0) delta += 65536;
        if (frameDelta < 0 && delta >= 0) delta -= 65536;
        seq = state->highest + delta;
        if (seq <= state->highest - CCFB_HISTORY) return;
        if (delta >= CCFB_HISTORY) state->earliest = state->nextReport = seq;
        if (state->earliest > seq) state->earliest = seq;
    }
    if (seq > state->highest) {
        state->highest = seq;
        state->highestFrame = frame;
    }
    CCFB_SAMPLE* sample = &state->samples[(uint64_t)seq % CCFB_HISTORY];
    if (sample->seq == seq) {
        if (ecn != 3 || sample->ecn == 3) return;
        sample->ecn = 3;
    }
    else {
        sample->seq = seq;
        sample->arrivalUs = us;
        sample->ecn = ecn;
    }
    if (seq < state->nextReport) {
        int64_t block = seq / CCFB_REPAIR_BLOCK;
        CCFB_RANGE* r = &state->repairs[block % CCFB_REPAIR_SLOTS];
        if (!r->end || r->begin / CCFB_REPAIR_BLOCK != block) {
            r->begin = seq;
            r->end = seq + 1;
        }
        if (seq < r->begin) r->begin = seq;
        if (seq >= r->end) r->end = seq + 1;
    }
}

static inline bool ccfbTakeRange(CCFB_RECEIVER* state, int64_t* begin, int64_t* end) {
    int64_t floor = state->highest - CCFB_HISTORY + 1;
    if (floor < state->earliest) floor = state->earliest;
    if (state->nextReport && state->nextReport <= state->highest) {
        *begin = state->nextReport - 16; // small overlap for reverse-path loss
        if (*begin < floor) *begin = floor;
        *end = state->nextReport = state->highest + 1;
        return true;
    }
    for (unsigned i = 0; i < CCFB_REPAIR_SLOTS; ++i) {
        CCFB_RANGE* r = &state->repairs[state->repairCursor];
        state->repairCursor = (state->repairCursor + 1) % CCFB_REPAIR_SLOTS;
        int64_t first = r->begin < floor ? floor : r->begin;
        int64_t stop = r->end;
        r->end = 0;
        if (first < stop) {
            *begin = first;
            *end = stop;
            return true;
        }
    }
    return false;
}

static inline uint32_t ccfbCompactNtp(uint64_t ntpUs) {
    return (uint32_t)((ntpUs / 1000000 << 16) + ((ntpUs % 1000000) << 16) / 1000000);
}

static inline size_t ccfbEncode(const CCFB_RECEIVER* state, int64_t begin, uint16_t count,
                                uint64_t nowUs, uint32_t rts, uint8_t* out) {
    if (count > CCFB_MAX_METRICS) return 0;
    size_t bytes = 20 + 4 * ((count + 1) / 2);
    out[0] = 0x8b;
    out[1] = 205;
    ccfbPut16(out + 2, (uint16_t)(bytes / 4 - 1));
    ccfbPut32(out + 4, 1); // receiver SSRC
    ccfbPut32(out + 8, 0); // Sunshine video SSRC
    ccfbPut16(out + 12, (uint16_t)begin);
    ccfbPut16(out + 14, count);
    for (int i = 0; i < count; ++i) {
        const CCFB_SAMPLE* s = &state->samples[(uint64_t)(begin + i) % CCFB_HISTORY];
        uint16_t word = 0;
        if (s->seq == begin + i) {
            uint16_t ato = 0x1fff;
            if (s->arrivalUs <= nowUs) {
                uint64_t age = nowUs - s->arrivalUs;
                ato = age > 0x1ffdULL * 1000000 / 1024 ? 0x1ffe : (uint16_t)((age * 1024 + 500000) / 1000000);
            }
            word = (uint16_t)(0x8000 | (s->ecn << 13) | ato);
        }
        ccfbPut16(out + 16 + 2 * i, word);
    }
    if (count & 1) ccfbPut16(out + 16 + 2 * count, 0);
    ccfbPut32(out + bytes - 4, rts);
    return bytes;
}

static inline bool ccfbValid(const uint8_t* p, size_t n) {
    if (n < 20 || n > CCFB_MAX_BYTES || p[0] != 0x8b || p[1] != 205 ||
        ccfbRead32(p + 8) != 0 ||
        n != 4u * (ccfbRead16(p + 2) + 1u)) return false;
    unsigned count = ccfbRead16(p + 14);
    return n == 20u + 4u * ((count + 1) / 2) &&
           (!(count & 1) || ccfbRead16(p + n - 6) == 0);
}
