#ifndef SCREENER_HANDOFF_H
#define SCREENER_HANDOFF_H

#include "sip.h"
#include <stdbool.h>
#include <stdint.h>

/* Decides when to ring the owner, when to join the two legs and when to give up.
 * It does no I/O: the call loop feeds it the dial state and carries out the action. */

typedef enum {
    HANDOFF_IDLE = 0, /* the AI has the call */
    HANDOFF_RINGING,  /* the owner's mobile is being rung; the caller waits */
    HANDOFF_BRIDGED,  /* caller and owner are talking; the AI is gone */
} handoff_state_t;

typedef enum {
    HANDOFF_ACT_NONE = 0,
    HANDOFF_ACT_DIAL,    /* ring the owner, then report the result with handoff_dialled() */
    HANDOFF_ACT_BRIDGE,  /* the owner answered */
    HANDOFF_ACT_GIVE_UP, /* nobody answered: stop ringing and give the caller back to the AI */
    HANDOFF_ACT_END,     /* the owner hung up, or the bridged call reached its cap */
} handoff_action_t;

typedef struct {
    bool enabled;   /* HANDOFF_NUMBER is set */
    handoff_state_t state;
    bool pending;   /* asked for, not yet dialled */
    bool auto_used; /* the AI may ring the owner once per call; the button has no such limit */
    uint64_t deadline_ms;
} handoff_t;

void handoff_init(handoff_t *h, bool enabled);
/* The AI judged the caller legitimate. True when the owner is (or is about to be) rung. */
bool handoff_request_auto(handoff_t *h);
/* The owner tapped Take call. */
void handoff_request_button(handoff_t *h);
handoff_action_t handoff_step(handoff_t *h, sip_dial_state_t dial, uint64_t now_ms, int max_s);
void handoff_dialled(handoff_t *h, bool ok, uint64_t now_ms, int ring_s);

/* 20 ms of ringing tone for the waiting caller, `elapsed_ms` into the ringing. */
void handoff_ringback(uint64_t elapsed_ms, int16_t pcm160[160]);

#endif
