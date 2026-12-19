#ifndef SCREENER_DRIVE_H
#define SCREENER_DRIVE_H

#include "ai.h"
#include "config.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

bool drive_upload_call(const screener_config_t *cfg,
                       const char *call_id, const char *caller,
                       const char *category, const char *summary,
                       const call_classification_t *cls,
                       const char *transcript, const char *end_reason,
                       uint64_t duration_ms,
                       const uint8_t *wav_bytes, size_t wav_len);

/* Takes ownership of transcript_owned and wav_owned (frees both when done). */
void drive_upload_async(const screener_config_t *cfg,
                        const char *call_id, const char *caller,
                        const char *category, const char *summary,
                        const call_classification_t *cls,
                        char *transcript_owned, const char *end_reason,
                        uint64_t duration_ms,
                        uint8_t *wav_owned, size_t wav_len);

/*
 * Wait for background uploads to finish (used at shutdown). Returns false if some are
 * still running after timeout_ms.
 */
bool drive_wait_idle(int timeout_ms);

#endif
