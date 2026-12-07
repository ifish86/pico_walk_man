#include "cd_toc.h"

#include <string.h>

#include "cd_cdb.h" /* cd_get_be16 / cd_get_be32 */

static cd_toc_err_t toc_parse_inner(const uint8_t *buf, size_t len, cd_toc_t *out);

cd_toc_err_t cd_toc_parse(const uint8_t *buf, size_t len, cd_toc_t *out) {
    memset(out, 0, sizeof(*out));
    cd_toc_err_t err = toc_parse_inner(buf, len, out);
    if (err != CD_TOC_OK) {
        /* Never hand back a half-filled TOC. A disc holding nothing but a
         * lead-out, for instance, would otherwise return an error with
         * has_leadout set, and a caller that checked only the flag would act
         * on a track list that was never parsed. */
        memset(out, 0, sizeof(*out));
    }
    return err;
}

static cd_toc_err_t toc_parse_inner(const uint8_t *buf, size_t len, cd_toc_t *out) {
    if (len < CD_TOC_HEADER_BYTES) {
        return CD_TOC_ERR_TOO_SHORT;
    }

    /* The header's length field counts the bytes that follow it, so the whole
     * response is that plus the two bytes of the field itself. */
    uint16_t data_len = cd_get_be16(&buf[0]);
    size_t declared = (size_t)data_len + 2u;
    if (declared < CD_TOC_HEADER_BYTES) {
        return CD_TOC_ERR_BAD_LENGTH;
    }

    /* Trust whichever is smaller. A drive may return less than it promised,
     * and the caller may have read less than the drive offered. */
    size_t usable = (declared < len) ? declared : len;

    out->first_track = buf[2];
    out->last_track = buf[3];

    /* Track numbers are 1..99. A disc with no tracks reports first > last. */
    if (out->first_track == 0 || out->first_track > CD_MAX_TRACKS ||
        out->last_track > CD_MAX_TRACKS) {
        return CD_TOC_ERR_BAD_TRACKS;
    }

    size_t off = CD_TOC_HEADER_BYTES;
    while (off + CD_TOC_DESCRIPTOR_BYTES <= usable) {
        const uint8_t *d = &buf[off];
        uint8_t number = d[2];
        uint8_t adr = (uint8_t)(d[1] >> 4);
        uint8_t control = (uint8_t)(d[1] & 0x0fu);
        int32_t lba = (int32_t)cd_get_be32(&d[4]);

        if (number == CD_LEADOUT_TRACK) {
            out->leadout_lba = lba;
            out->has_leadout = true;
        } else if (number >= 1 && number <= CD_MAX_TRACKS) {
            if (out->count < CD_MAX_TRACKS) {
                cd_track_t *t = &out->tracks[out->count++];
                t->number = number;
                t->adr = adr;
                t->control = control;
                t->start_lba = lba;
                t->length_sectors = 0;
                t->is_audio = cd_control_is_audio(control);
            }
        }
        /* Anything else (session numbers, vendor entries) is ignored. */

        off += CD_TOC_DESCRIPTOR_BYTES;
    }

    if (out->count == 0) {
        return CD_TOC_ERR_NO_TRACKS;
    }

    /* Each track runs to the start of the next one; the last runs to the
     * lead-out. Without a lead-out the final length stays zero rather than
     * being guessed. */
    for (uint8_t i = 0; i + 1 < out->count; i++) {
        int32_t here = out->tracks[i].start_lba;
        int32_t next = out->tracks[i + 1].start_lba;
        out->tracks[i].length_sectors = (next > here) ? (uint32_t)(next - here) : 0u;
    }
    if (out->has_leadout) {
        cd_track_t *last = &out->tracks[out->count - 1];
        out->tracks[out->count - 1].length_sectors =
            (out->leadout_lba > last->start_lba)
                ? (uint32_t)(out->leadout_lba - last->start_lba)
                : 0u;
    }

    return CD_TOC_OK;
}

uint32_t cd_toc_audio_sectors(const cd_toc_t *toc) {
    uint32_t total = 0;
    for (uint8_t i = 0; i < toc->count; i++) {
        if (toc->tracks[i].is_audio) {
            total += toc->tracks[i].length_sectors;
        }
    }
    return total;
}

uint8_t cd_toc_audio_count(const cd_toc_t *toc) {
    uint8_t n = 0;
    for (uint8_t i = 0; i < toc->count; i++) {
        if (toc->tracks[i].is_audio) {
            n++;
        }
    }
    return n;
}

const cd_track_t *cd_toc_find_track(const cd_toc_t *toc, uint8_t number) {
    for (uint8_t i = 0; i < toc->count; i++) {
        if (toc->tracks[i].number == number) {
            return &toc->tracks[i];
        }
    }
    return NULL;
}

const char *cd_toc_err_str(cd_toc_err_t err) {
    switch (err) {
        case CD_TOC_OK:               return "ok";
        case CD_TOC_ERR_TOO_SHORT:    return "response shorter than the 4-byte header";
        case CD_TOC_ERR_BAD_LENGTH:   return "TOC data length field is nonsense";
        case CD_TOC_ERR_BAD_TRACKS:   return "first/last track numbers out of range";
        case CD_TOC_ERR_NO_TRACKS:    return "no track descriptors present";
        default:                      return "unknown error";
    }
}
