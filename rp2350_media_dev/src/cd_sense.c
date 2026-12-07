#include "cd_sense.h"

cd_media_status_t cd_sense_classify(uint8_t sense_key, uint8_t asc, uint8_t ascq) {
    switch (sense_key & 0x0fu) {
        case CD_SENSE_NO_SENSE:
        case CD_SENSE_RECOVERED:
            return CD_MEDIA_READY;

        case CD_SENSE_NOT_READY:
            if (asc == 0x3a) {
                /* Medium not present. ASCQ 0x02 says the tray is open, which
                 * is worth distinguishing for the UI. */
                return (ascq == 0x02) ? CD_MEDIA_TRAY_OPEN : CD_MEDIA_ABSENT;
            }
            if (asc == 0x04) {
                switch (ascq) {
                    case 0x01: return CD_MEDIA_BECOMING_READY;   /* spinning up */
                    case 0x02: return CD_MEDIA_NEEDS_START;      /* needs START STOP UNIT */
                    default:   return CD_MEDIA_BECOMING_READY;
                }
            }
            return CD_MEDIA_OTHER_ERROR;

        case CD_SENSE_UNIT_ATTENTION:
            /* 0x28/0x00 is the not-ready-to-ready transition: a disc was just
             * loaded. 0x29/xx is a power-on or bus reset. Either way anything
             * cached about the disc is now suspect. */
            if (asc == 0x28 || asc == 0x29) {
                return CD_MEDIA_CHANGED;
            }
            if (asc == 0x3a) {
                return CD_MEDIA_ABSENT;
            }
            return CD_MEDIA_CHANGED;

        case CD_SENSE_MEDIUM_ERROR:
            /* 0x11 is an unrecovered read error; 0x02/0x03 are seek and track
             * following failures, which for our purposes are the same thing:
             * this sector is not coming back. */
            if (asc == 0x11 || asc == 0x02 || asc == 0x03) {
                return CD_MEDIA_UNRECOVERABLE_READ;
            }
            return CD_MEDIA_OTHER_ERROR;

        case CD_SENSE_ILLEGAL_REQUEST:
            return CD_MEDIA_ILLEGAL_REQUEST;

        default:
            return CD_MEDIA_OTHER_ERROR;
    }
}

bool cd_media_is_transient(cd_media_status_t status) {
    return status == CD_MEDIA_BECOMING_READY ||
           status == CD_MEDIA_NEEDS_START ||
           status == CD_MEDIA_CHANGED;
}

bool cd_media_invalidates_toc(cd_media_status_t status) {
    return status != CD_MEDIA_READY;
}

const char *cd_media_status_str(cd_media_status_t status) {
    switch (status) {
        case CD_MEDIA_READY:               return "ready";
        case CD_MEDIA_ABSENT:              return "no disc";
        case CD_MEDIA_TRAY_OPEN:           return "tray open";
        case CD_MEDIA_BECOMING_READY:      return "becoming ready";
        case CD_MEDIA_NEEDS_START:         return "needs START STOP UNIT";
        case CD_MEDIA_CHANGED:             return "medium changed";
        case CD_MEDIA_UNRECOVERABLE_READ:  return "unrecoverable read error";
        case CD_MEDIA_ILLEGAL_REQUEST:     return "illegal request";
        case CD_MEDIA_OTHER_ERROR:         return "other error";
        default:                           return "unknown";
    }
}

const char *cd_sense_key_str(uint8_t sense_key) {
    switch (sense_key & 0x0fu) {
        case 0x00: return "NO SENSE";
        case 0x01: return "RECOVERED ERROR";
        case 0x02: return "NOT READY";
        case 0x03: return "MEDIUM ERROR";
        case 0x04: return "HARDWARE ERROR";
        case 0x05: return "ILLEGAL REQUEST";
        case 0x06: return "UNIT ATTENTION";
        case 0x07: return "DATA PROTECT";
        case 0x0b: return "ABORTED COMMAND";
        default:   return "other";
    }
}
