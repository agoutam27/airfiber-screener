#include "handoff.h"

#include <string.h>

void handoff_init(handoff_t *h, bool enabled) {
    memset(h, 0, sizeof(*h));
    h->enabled = enabled;
}

bool handoff_request_auto(handoff_t *h) {
    if (!h->enabled) return false;
    if (h->state != HANDOFF_IDLE || h->pending) return true;
    if (h->auto_used) return false;
    h->auto_used = true;
    h->pending = true;
    return true;
}

void handoff_request_button(handoff_t *h) {
    if (h->enabled && h->state == HANDOFF_IDLE) h->pending = true;
}

handoff_action_t handoff_step(handoff_t *h, sip_dial_state_t dial, uint64_t now_ms, int max_s) {
    switch (h->state) {
    case HANDOFF_IDLE:
        if (!h->pending) return HANDOFF_ACT_NONE;
        h->pending = false;
        return HANDOFF_ACT_DIAL;
    case HANDOFF_RINGING:
        if (dial == SIP_DIAL_ANSWERED) {
            h->state = HANDOFF_BRIDGED;
            h->deadline_ms = now_ms + (uint64_t)max_s * 1000ULL;
            return HANDOFF_ACT_BRIDGE;
        }
        if (dial != SIP_DIAL_CALLING || now_ms >= h->deadline_ms) {
            h->state = HANDOFF_IDLE;
            return HANDOFF_ACT_GIVE_UP;
        }
        return HANDOFF_ACT_NONE;
    case HANDOFF_BRIDGED:
        if (dial != SIP_DIAL_ANSWERED || now_ms >= h->deadline_ms) return HANDOFF_ACT_END;
        return HANDOFF_ACT_NONE;
    }
    return HANDOFF_ACT_NONE;
}

void handoff_dialled(handoff_t *h, bool ok, uint64_t now_ms, int ring_s) {
    if (!ok) return;
    h->state = HANDOFF_RINGING;
    h->deadline_ms = now_ms + (uint64_t)ring_s * 1000ULL;
}

/* 400 Hz at 8 kHz repeats every 20 samples, so a table avoids libm. */
static const int16_t TONE[20] = {0,    773,   1469,  2023,  2378,  2500,  2378,  2023,  1469,  773,
                                 0,    -773,  -1469, -2023, -2378, -2500, -2378, -2023, -1469, -773};

void handoff_ringback(uint64_t elapsed_ms, int16_t pcm160[160]) {
    uint64_t at = elapsed_ms % 3000; /* Indian ringback cadence: 0.4 on, 0.2 off, 0.4 on, 2.0 off */
    bool on = at < 400 || (at >= 600 && at < 1000);
    for (int i = 0; i < 160; i++) pcm160[i] = on ? TONE[i % 20] : 0;
}
