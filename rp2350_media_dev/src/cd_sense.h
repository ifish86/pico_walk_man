/*
 * SCSI sense data interpretation. Pure C -- no SDK dependencies,
 * host-testable.
 *
 * Section 6 of the proposal lists the conditions that matter: no medium,
 * becoming ready, medium changed, unrecoverable read error. This turns a
 * (sense key, ASC, ASCQ) triple into one of those, so the player's state
 * machine never has to carry a table of SCSI codes.
 */
#ifndef CD_SENSE_H
#define CD_SENSE_H

#include <stdbool.h>
#include <stdint.h>

/* Sense keys we care about. */
#define CD_SENSE_NO_SENSE      0x00
#define CD_SENSE_RECOVERED     0x01
#define CD_SENSE_NOT_READY     0x02
#define CD_SENSE_MEDIUM_ERROR  0x03
#define CD_SENSE_HARDWARE_ERROR 0x04
#define CD_SENSE_ILLEGAL_REQUEST 0x05
#define CD_SENSE_UNIT_ATTENTION 0x06

typedef enum {
    /* The drive is ready and a medium is loaded. */
    CD_MEDIA_READY = 0,
    /* No disc in the drive. */
    CD_MEDIA_ABSENT,
    /* Tray is open. */
    CD_MEDIA_TRAY_OPEN,
    /* Spinning up or otherwise on its way; retry shortly. */
    CD_MEDIA_BECOMING_READY,
    /* Needs an explicit START STOP UNIT before it will do anything. */
    CD_MEDIA_NEEDS_START,
    /* The medium may have changed: any cached TOC is now stale. */
    CD_MEDIA_CHANGED,
    /* A sector could not be read even after the drive's own retries. */
    CD_MEDIA_UNRECOVERABLE_READ,
    /* The drive rejected the command itself, not the medium. */
    CD_MEDIA_ILLEGAL_REQUEST,
    /* Anything else. */
    CD_MEDIA_OTHER_ERROR
} cd_media_status_t;

/* Classify a sense triple. */
cd_media_status_t cd_sense_classify(uint8_t sense_key, uint8_t asc, uint8_t ascq);

/* True when the right response is to wait and try the same thing again. */
bool cd_media_is_transient(cd_media_status_t status);

/* True when any cached TOC must be discarded. */
bool cd_media_invalidates_toc(cd_media_status_t status);

const char *cd_media_status_str(cd_media_status_t status);
const char *cd_sense_key_str(uint8_t sense_key);

#endif
